param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk",
      [string]$NdkVersion = '28.2.13676358',
      [string]$CmakeVersion = '3.31.6')

$ErrorActionPreference = 'Stop'
$oldPath = $env:Path
$ndk = "$Sdk\ndk\$NdkVersion"
$llvm = "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin"
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    $env:Path = "$Sdk\cmake\$CmakeVersion\bin;$oldPath"
    $art = Join-Path $pwd '.lab/art-16'
    New-Item -ItemType Directory -Force $art | Out-Null
    $header = "$art\native_bridge.h"
    $digest = '81DF946FD09FBE2FD0F2F62FA468FF2644C94402D2BEC4448730D2CB5E8A4847'
    if (!(Test-Path -LiteralPath $header)) {
        $url = 'https://android.googlesource.com/platform/art/+/android-16.0.0_r1/libnativebridge/include/nativebridge/native_bridge.h?format=TEXT'
        $encoded = & curl.exe -fLsS --retry 2 --max-time 30 $url
        if ($LASTEXITCODE) { throw 'Cannot fetch pinned ART header' }
        $bytes = [Convert]::FromBase64String($encoded)
        if ([Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)) -ne $digest) {
            throw 'Unexpected ART header content'
        }
        [IO.File]::WriteAllBytes($header, $bytes)
    }
    if ((Get-FileHash -LiteralPath $header).Hash -ne $digest) { throw 'ART header hash mismatch' }
    cmake -S . -B build-art -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake" "-DOPENBRIDGE_ART_INCLUDE=$art" -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
    if ($LASTEXITCODE) { throw 'ART build configuration failed' }
    cmake --build build-art --target openbridge_art ob-art-test
    if ($LASTEXITCODE) { throw 'ART bridge build failed' }
    & "$llvm\llvm-strip.exe" --strip-unneeded -o build-art/libopenbridge.so build-art/symbols/libopenbridge.so
    if ($LASTEXITCODE) { throw 'Cannot strip bridge debug symbols' }
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared '-Wl,-soname,libobcritical.so' examples/art/critical.c -o build-art/libobcritical.so
    if ($LASTEXITCODE) { throw 'Cannot build ARM64 lifecycle test' }
} finally {
    $env:Path = $oldPath
    Pop-Location
}
