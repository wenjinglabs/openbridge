# Building and testing OpenBridge

The development branch includes [Phase 1](../benchmarks/PHASE1.md) and [Phase 2](../benchmarks/PHASE2.md) of OpenBridge 2.0. The 1.0.0 release files are unchanged. CMake remembers options in each build tree. Use a separate directory per variant or use [build-phase2.ps1](../benchmarks/build-phase2.ps1) after preparing the ART header.

| CMake option | Default | Scope |
| --- | --- | --- |
| `OPENBRIDGE_JIT_LEAVES` | ON | Eligible bounded integer functions in eager, journaled GuestProcess instances |
| `OPENBRIDGE_JNI_GENERAL` | ON | Precomputed integer and reference arguments for ART |
| `OPENBRIDGE_JIT_LOANS` | ON | Checked windows for temporary JNI mappings and stack iterators, with separate slots for narrow and wide accesses |
| `OPENBRIDGE_JIT_LAZY_FP` | ON | Delay the MXCSR switch until a block needs guest FP controls in mixed code |
| `OPENBRIDGE_JNI_TEXT` | ON | Direct aligned UTF-16 region copies and modified UTF-8 sizing and encoding |
| `OPENBRIDGE_JNI_BUFFERS` | ON | Per-call guest address ranges and one reusable buffer of at most 128 KiB per library |
| `OPENBRIDGE_JNI_CHAR_LEASES` | ON | Temporary read-only ART views for eligible long UTF-16 strings |
| `OPENBRIDGE_PROFILE_ART` | OFF | Diagnostic samples on stderr. Keep disabled for performance measurements |

The Phase 2 `fallback` build disables the five new options together. It retains the shared changes to memory ownership and the Phase 1 optimizations. Use the [Phase 1 checkout](https://github.com/wenjinglabs/openbridge/tree/9171fb6b991441265805cc8ce14131aa2f05df26) for the actual baseline.

## Windows host

The reference build uses Windows x64, PowerShell 7, Visual Studio C++ x64 build tools, CPython 3.12, Android SDK CMake 3.31.6 with Ninja, and Android NDK 28.2.13676358. The default SDK path is `%LOCALAPPDATA%\Android\Sdk`. Pass `-Sdk` to either build script to override it.

The following script uses Ninja in `build`, compiles the ARM64 fixtures, runs the native and Python checks, and cross-compiles the runner for Android x86_64. The host-only commands in the README use `build-host` separately.

```powershell
./tools/build.ps1
./build/ob-run.exe build/add.bin 14 15
./build/ob-func.exe build/libob.so --symbol transform --data build/values.bin 20000 3 4
```

Optional differential tests use Unicorn and pyelftools installed in an isolated environment.

```powershell
python -m venv .lab/venv
./.lab/venv/Scripts/python.exe -m pip install -r tools/requirements-oracle.txt
./tools/build.ps1 -Oracle
```

The atomic suite also checks signed min/max against a Python reference. The pinned Unicorn version differs on a subset of signed cases. The test prints the number of disagreements explicitly. Optional QEMU comparisons in `tests/atomic_oracle.py` require an existing WSL setup and qemu-aarch64-static.

## Android Native Bridge

```powershell
./tools/build-art.ps1
```

The script fetches the [Android 16 r1 interface header](https://android.googlesource.com/platform/art/+/android-16.0.0_r1/libnativebridge/include/nativebridge/native_bridge.h), checks its SHA-256, and builds these outputs in `build-art`.

| Artifact | Architecture | Use |
| --- | --- | --- |
| libopenbridge.so | Android x86_64 | Stripped ART plugin |
| ob-art-test | Android x86_64 | NativeBridgeItf lifecycle test |
| libobcritical.so | Android arm64-v8a | Tiny guest library used by the test |
| symbols/libopenbridge.so | Android x86_64 | Local symbol file, excluded from releases |

The Android ZIP contains the three runtime files. The ARM64 file is under `arm64-v8a/`. For a local build, put that file into the same subdirectory before following the next example.

### Standalone plugin test

Use a disposable Android 16 x86_64 AOSP test device with ADB available. Set `$serial` to the device you intend to test. These commands run the test executable in a temporary directory. They do not install the plugin system-wide. Run from the extracted Android ZIP.

```powershell
$serial = 'YOUR_TEST_DEVICE'
$dir = '/data/local/tmp/ob-' + [guid]::NewGuid().ToString('N')
adb -s $serial shell "mkdir -m 700 $dir && mkdir $dir/arm64-v8a"
if ($LASTEXITCODE) { throw 'Could not create test directory' }
adb -s $serial push libopenbridge.so ob-art-test "$dir/"
adb -s $serial push arm64-v8a/libobcritical.so "$dir/arm64-v8a/"
adb -s $serial shell "cd $dir && chmod 700 ob-art-test && ./ob-art-test $dir/libopenbridge.so $dir/arm64-v8a"
adb -s $serial shell "cd $dir && rm -f ob-art-test libopenbridge.so arm64-v8a/libobcritical.so && rmdir arm64-v8a && cd .. && rmdir $dir"
```

Look for `PASS: NativeBridgeItf v8`. The test exercises namespace callbacks, critical calls, 1,200 worker calls, stale handles and library reload. The Phase 1 fixture also checks regular JNI arguments, object tokens, reentry and unload during a live callback. Build the guest fixture and test executable from the same checkout. Loading Android applications requires a compatible OS image integrated with Native Bridge. The distribution does not modify system images.

## Reporting results

Include the version, target architecture, failing sample or minimal reproducer, and the command used. Remove local paths, device identifiers, private APKs and credentials from logs. Do not post secrets in issues.
