# Build only the additional entrypoint. Bench comes from the original APK.
param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk", [string]$JavaHome = $env:JAVA_HOME)
$ErrorActionPreference='Stop'
Push-Location "$PSScriptRoot/../.."
$old=$env:JAVA_HOME
try {
    $env:JAVA_HOME=$JavaHome
    $android="$Sdk/platforms/android-36/android.jar"
    $dest='build-bench/standalone'
    New-Item -Force -ItemType Directory $dest | Out-Null
    & "$JavaHome/bin/javac.exe" --release 11 -encoding UTF-8 -cp "$android;build-bench" -d $dest benchmarks/android/Standalone.java
    if ($LASTEXITCODE) {throw 'javac failed'}
    & "$Sdk/build-tools/36.0.0/d8.bat" --min-api 29 --lib $android --classpath build-bench --output $dest "$dest/ob/Standalone.class"
    if ($LASTEXITCODE) {throw 'D8 failed'}
} finally {
    $env:JAVA_HOME=$old
    Pop-Location
}
