#requires -Version 7.0
# Use build-phase1.ps1 or build-phase2.ps1 to select the experiment matrix.
param([string]$Sdk, [string]$PreviousSource, [string]$CandidateSource,
      [ValidateSet(1,2)][int]$Phase, [string[]]$Targets)
$ErrorActionPreference = 'Stop'
$oldPath = $env:Path
Push-Location "$PSScriptRoot/.."
try {
    $env:Path = "$Sdk/cmake/3.31.6/bin;$oldPath"
    $ndk = "$Sdk/ndk/28.2.13676358"
    $llvm = "$ndk/toolchains/llvm/prebuilt/windows-x86_64/bin"
    $art = "$pwd/.lab/art-16"
    if (!(Test-Path -LiteralPath "$art/native_bridge.h") -or
        (Get-FileHash -LiteralPath "$art/native_bridge.h").Hash -ne '81DF946FD09FBE2FD0F2F62FA468FF2644C94402D2BEC4448730D2CB5E8A4847') {
        throw 'First run ./tools/build-art.ps1 to prepare the pinned ART interface'
    }
    $out = "build-bench/phase$Phase-bin"
    New-Item -ItemType Directory -Force $out | Out-Null
    foreach ($name in $Targets) {
        $dir = "build-p$Phase-$name"
        $source = $pwd.Path
        $flags = @()
        if ($name -eq 'previous') {
            if (!$PreviousSource) { throw 'Specify -PreviousSource with the baseline checkout' }
            $source = (Resolve-Path -LiteralPath $PreviousSource).Path
        } else {
            if ($CandidateSource) { $source = (Resolve-Path -LiteralPath $CandidateSource).Path }
            $leaves = if ($name -in 'no-leaves','diagnostic') { 'OFF' } else { 'ON' }
            $plan = if ($name -eq 'no-plan') { 'OFF' } else { 'ON' }
            $profile = if ($name -eq 'diagnostic') { 'ON' } else { 'OFF' }
            $flags = @("-DOPENBRIDGE_JIT_LEAVES=$leaves","-DOPENBRIDGE_JNI_GENERAL=$plan","-DOPENBRIDGE_PROFILE_ART=$profile")
            if ($Phase -eq 2) {
                $switches = [ordered]@{
                    'no-text' = 'JNI_TEXT'
                    'no-buffers' = 'JNI_BUFFERS'
                    'no-char-leases' = 'JNI_CHAR_LEASES'
                    'no-loans' = 'JIT_LOANS'
                    'no-lazy-fp' = 'JIT_LAZY_FP'
                }
                foreach ($option in $switches.Keys) {
                    $value = if ($name -eq $option -or $name -eq 'fallback') { 'OFF' } else { 'ON' }
                    $flags += "-DOPENBRIDGE_$($switches[$option])=$value"
                }
            }
        }
        cmake -S $source -B $dir -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake" `
            "-DOPENBRIDGE_ART_INCLUDE=$art" -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-29 `
            -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF @flags
        if ($LASTEXITCODE) { throw "Configuration failed for $name" }
        cmake --build $dir --target openbridge_art
        if ($LASTEXITCODE) { throw "Build failed for $name" }
        & "$llvm/llvm-strip.exe" --strip-unneeded -o "$out/$name.so" "$dir/symbols/libopenbridge.so"
        if ($LASTEXITCODE) { throw "Strip failed for $name" }
        Write-Output "$name $((Get-FileHash -LiteralPath "$out/$name.so").Hash)"
    }
} finally {
    $env:Path = $oldPath
    Pop-Location
}
