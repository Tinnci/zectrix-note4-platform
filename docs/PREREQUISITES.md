# Development prerequisites

Set up Linux/macOS tools, network access and device safety here.
[Quick start](QUICK_START.md) contains the build steps. Environment setup does
not authorize flashing, erasing or eFuse writes.

## Host

The supported development hosts are Linux and macOS. Required commands are:

```text
gcc git make flex bison gperf python3 cmake ninja ccache
github-cli jq rg curl uv bun
```

The host CLI simulator needs a C++17 compiler. Its integration tests use Python
3 through `uv`; USB PTY tests install their declared pyserial dependency.
The book-transfer integration tests use Bun 1.4.2 and local TCP sockets.
They need no connected device. HA bridge tests use the committed Bun lockfile.

Install ESP-IDF v5.5.2 with the official installer and the `esp32s3` target.
The qualified CMake version is 3.30.5. Install JDK 21 and Android SDK platform
37.0 (`platforms;android-37.0`), build-tools 37.0.0 and platform-tools for the
companion application.

Activate the environment per shell with the project helper. It selects
`esp32s3`, places the IDF Python environment before CMake, selects JDK 21 when
it can find one and uses the normal Android SDK location for the host:

```bash
source tools/activate-dev-env.sh
tools/check-dev-env.sh
```

Override non-standard locations before activation with
`NOTE4_IDF_PATH`, `NOTE4_IDF_PYTHON_ENV_PATH`,
`NOTE4_CMAKE_BIN_DIR`, `NOTE4_JAVA_HOME` and
`NOTE4_ANDROID_SDK_ROOT`. Do not put machine-specific absolute paths in the
repository.

Do not activate an ESP-IDF environment unconditionally from the shell startup
file. The admission test validates the controlled, materialized submodule set.
The minimal firmware build does not require unrelated MQTT, target or
OpenThread submodules to be initialized.

Build firmware through the project wrapper so a clean checkout cannot fall
back to ESP-IDF's default `esp32` target and ccache remains enabled:

```bash
tools/build-firmware.sh --clean
tools/capture-build-provenance.sh
```

The Android project uses its committed Gradle Wrapper. Do not require or use a
globally installed Gradle distribution:

```bash
tools/test-android-companion.sh
NOTE4_ANDROID_CLEAN=1 tools/test-android-companion.sh
```

## Network

The proxy must reach all of these endpoints:

```text
https://github.com
https://api.github.com
https://components.espressif.com
https://dl.google.com/android/repository/repository2-1.xml
https://services.gradle.org
https://bun.sh
```

GitHub API `EOF` failures are transport failures. Retry the request and record
the failure. Do not change repository state to compensate for a transient
proxy error.

## GitHub CLI

Use `gh milestone` for daily milestone operations, `gh issue` for issues, and
`gh label` for labels. Use `gh api` for idempotent bootstrap and special
fields. `gh-milestone` is optional command-syntax convenience only. It does
not repair proxy transport EOF failures. It is not a prerequisite gate.

## Windows on Arm (WSL2 linux-arm64)

Windows on Arm (`arm64`) has no native `xtensa-esp-elf` ESP-IDF host binaries.
Use **WSL2 (`Ubuntu-24.04`, `aarch64`)** so ESP-IDF, CMake, `uv`, Bun, JDK 21, and
the host test suite run natively on `linux-arm64`:

1. Install ESP-IDF `v6.1.1` (`esp32s3`) inside WSL2. In mainland China, set
   `IDF_GITHUB_ASSETS="dl.espressif.cn/github_assets"` and configure `pip` /
   `uv` to use `https://mirrors.nju.edu.cn/pypi/web/simple`.
2. For Android builds on `linux-arm64`, AGP's default Maven `aapt2` is `x86_64`.
   Install a native `aarch64` `aapt2` (e.g. `lzhiyong/android-sdk-tools`
   `v37.0.0` `android-sdk-tools-static-aarch64.zip`) and set
   `android.aapt2FromMavenOverride=/path/to/aapt2` in `~/.gradle/gradle.properties`.
   You can also use `aria2c` to pre-seed `~/.gradle/wrapper/dists/` and
   `~/.gradle/init.d/mirrors.gradle` to rewrite Maven/Google URLs to a mirror.

## EPD gate

Keep optical analysis in the EPD Lab repository's own environment. Do not
install scientific Python packages globally. Fix the camera, illumination,
exposure, gain, white balance, focus, temperature and battery conditions
before collecting baseline measurements.
