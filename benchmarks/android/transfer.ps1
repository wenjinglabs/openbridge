param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk", [string]$JavaHome = $env:JAVA_HOME)
$ErrorActionPreference='Stop'
Push-Location "$PSScriptRoot/../.."
$old=$env:JAVA_HOME
try {
    $env:JAVA_HOME=$JavaHome
    $android="$Sdk/platforms/android-36/android.jar"
    $dest='build-bench/transfer'
    $cc="$Sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
    foreach ($abi in @('arm64-v8a','x86_64')) {
        $target=if($abi -eq 'arm64-v8a') {'aarch64'} else {'x86_64'}
        New-Item -Force -ItemType Directory "$dest/$abi" | Out-Null
        & $cc "--target=$target-linux-android29" -O2 -fPIC -shared '-Wl,-z,defs' '-Wl,-soname,libobtransfer.so' benchmarks/android/transfer.c -o "$dest/$abi/libobtransfer.so"
        if ($LASTEXITCODE) {throw "clang failed for $abi"}
    }
    & "$JavaHome/bin/javac.exe" --release 11 -encoding UTF-8 -cp $android -d $dest benchmarks/android/Transfer.java
    if ($LASTEXITCODE) {throw 'javac failed'}
    & "$Sdk/build-tools/36.0.0/d8.bat" --min-api 29 --lib $android --output $dest "$dest/ob/Transfer.class"
    if ($LASTEXITCODE) {throw 'D8 failed'}
} finally {
    $env:JAVA_HOME=$old
    Pop-Location
}
