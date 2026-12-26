#requires -Version 7.0
param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk", [string]$JavaHome = $env:JAVA_HOME)
$ErrorActionPreference = 'Stop'
$llvm = "$Sdk\ndk\28.2.13676358\toolchains\llvm\prebuilt\windows-x86_64\bin"
$android = "$Sdk\platforms\android-36\android.jar"
$old = $env:JAVA_HOME
Push-Location "$PSScriptRoot/../.."
try {
    $env:JAVA_HOME = $JavaHome
    foreach ($target in 'aarch64','x86_64') {
        $abi = if ($target -eq 'aarch64') { 'arm64-v8a' } else { 'x86_64' }
        New-Item -ItemType Directory -Force "build-bench/$abi" | Out-Null
        & "$llvm/clang.exe" "--target=$target-linux-android29" -O2 -fPIC -shared -ffp-contract=off '-Wl,-soname,libobwork.so' '-Wl,-z,defs' benchmarks/android/work.c -o "build-bench/$abi/libobwork.so"
        if ($LASTEXITCODE) { throw "Clang failed for $target" }
    }
    & "$JavaHome/bin/javac.exe" --release 11 -encoding UTF-8 -cp $android -d build-bench benchmarks/android/Bench.java benchmarks/android/Driver.java
    if ($LASTEXITCODE) { throw 'javac failed' }
    $bt = "$Sdk/build-tools/36.0.0"
    & "$bt/d8.bat" --min-api 29 --lib $android --output build-bench build-bench/ob/Bench.class build-bench/ob/Driver.class
    if ($LASTEXITCODE) { throw 'D8 failed' }
    $store = 'build-bench/local.jks'
    if (!(Test-Path -LiteralPath $store)) {
        & "$JavaHome/bin/keytool.exe" -genkeypair -keystore $store -alias bench -storepass android -keypass android -dname 'CN=Local benchmark' -keyalg RSA -validity 365
        if ($LASTEXITCODE) { throw 'Local test key failed' }
    }
    foreach ($id in 'arm','x64') {
        $abi = if ($id -eq 'arm') { 'arm64-v8a' } else { 'x86_64' }
        $manifest = (Get-Content -Raw benchmarks/android/AndroidManifest.xml).Replace('ABI_ID', $id)
        Set-Content -Encoding utf8NoBOM build-bench/AndroidManifest.xml $manifest
        & "$bt/aapt2.exe" link -I $android --manifest build-bench/AndroidManifest.xml -o build-bench/base.apk
        if ($LASTEXITCODE) { throw 'aapt2 failed' }
        python -c "import zipfile; z=zipfile.ZipFile('build-bench/base.apk','a'); z.write('build-bench/classes.dex','classes.dex'); z.write('build-bench/$abi/libobwork.so','lib/$abi/libobwork.so'); z.close()"
        if ($LASTEXITCODE) { throw 'APK assembly failed' }
        & "$bt/zipalign.exe" -f -P 16 4 build-bench/base.apk build-bench/aligned.apk
        if ($LASTEXITCODE) { throw 'zipalign failed' }
        & "$bt/apksigner.bat" sign --ks $store --ks-pass pass:android --out "build-bench/$id.apk" build-bench/aligned.apk
        if ($LASTEXITCODE) { throw 'APK signing failed' }
        & "$bt/apksigner.bat" verify "build-bench/$id.apk"
        if ($LASTEXITCODE) { throw 'Signature verification failed' }
    }
} finally {
    $env:JAVA_HOME = $old
    Pop-Location
}
