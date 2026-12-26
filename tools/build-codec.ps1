param([Parameter(Mandatory)][string]$Llvm,
      [Parameter(Mandatory)][string]$Output,
      [ValidateSet("aarch64","x86_64")][string]$Arch = "aarch64",
      [switch]$Jni, [switch]$Paged)
$ErrorActionPreference = 'Stop'
$target = "$Arch-linux-android"
$archive = "$Llvm\..\sysroot\usr\lib\$target\libz.a"
if (!(Test-Path -LiteralPath $archive)) { throw "Missing NDK static library: $archive" }
$soname = Split-Path -Leaf $Output
$flags = @('-D_FORTIFY_SOURCE=2','-fstack-protector-strong','-ffunction-sections','-fdata-sections')
if ($Jni) { $flags += @('-DOB_CODEC_JNI','examples/codec/jni.c') }
if ($Paged) {
    if ($Arch -ne "aarch64") { throw 'The paging fixture uses AArch64 assembly' }
    $flags += @('-Wl,--undefined=ob_codec_spacing', 'examples/codec/spacing.S')
}
$flags += "-Wl,-soname,$soname,--gc-sections,-z,defs,--exclude-libs,libz.a,--pack-dyn-relocs=android+relr,--use-android-relr-tags"
& "$Llvm\clang.exe" "--target=$($target)29" -O2 -fPIC -shared @flags examples/codec/codec.c $archive -o $Output
if ($LASTEXITCODE) { throw "Cannot build $Arch NDK codec sample" }
