param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk",
      [string]$NdkVersion = '28.2.13676358',
      [string]$CmakeVersion = '3.31.6',
      [switch]$Oracle)
$ErrorActionPreference = 'Stop'
$ndk = "$Sdk\ndk\$NdkVersion"
$llvm = "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'MSVC x64 build tools required' }
$oldPath = $env:Path
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    $env:Path = "$Sdk\cmake\$CmakeVersion\bin;$oldPath"
    # CMake and Ninja must see the same encoding for localized /showIncludes.
    $codepage = (cmd.exe /d /c chcp) -replace '\D',''
    $line = 'chcp 65001 >nul && call "' + $vs + '\Common7\Tools\VsDevCmd.bat" -no_logo -arch=x64 && cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build --output-on-failure'
    try {
        & cmd.exe /d /c $line
        if ($LASTEXITCODE) { throw 'Host build or tests failed' }
    } finally {
        if ($codepage) { cmd.exe /d /c "chcp $codepage >nul" }
    }
    & "$llvm\clang.exe" --target=aarch64-linux-android28 -c examples/add.S -o build/add.o
    if ($LASTEXITCODE) { throw 'Assembly failed' }
    & "$llvm\llvm-objcopy.exe" -O binary --only-section=.text build/add.o build/add.bin
    if ($LASTEXITCODE) { throw 'Extraction failed' }
    $result = & .\build\ob-run.exe build/add.bin 14 15
    if ($LASTEXITCODE -or ($result | ConvertFrom-Json).x[0] -ne '0x000000000000002a') { throw 'JIT sample failed' }
    Write-Output 'NDK sample: 20 + 21 + 1 = 42'
    foreach ($name in 'array0','array2','records','recursive') {
        if ($name.StartsWith('array')) {
            $flags = @("-O$($name[-1])",'-fno-vectorize','-fno-slp-vectorize','-fno-unroll-loops','examples/array.c')
        } else {
            $flags = @("examples/$name.S")
        }
        & "$llvm\clang.exe" --target=aarch64-linux-android28 -c @flags -o "build/$name.o"
        if ($LASTEXITCODE) { throw "Cannot build $name" }
        & "$llvm\llvm-objcopy.exe" -O binary --only-section=.text "build/$name.o" "build/$name.bin"
        if ($LASTEXITCODE) { throw "Cannot extract $name" }
    }
    [IO.File]::WriteAllBytes("$pwd/build/values.bin", [byte[]](1,0,0,0,2,0,0,0,3,0,0,0))
    foreach ($name in 'array0','array2') {
        $result = & ./build/ob-func.exe "build/$name.bin" --data build/values.bin 20000 3 4
        if ($LASTEXITCODE -or ($result | ConvertFrom-Json).x[0] -ne '0x0000000000000012' -or
            ($result | ConvertFrom-Json).data_hex -ne '050000000600000007000000') { throw "Sample failed: $name" }
    }
    $result = & ./build/ob-func.exe build/recursive.bin a
    if ($LASTEXITCODE -or ($result | ConvertFrom-Json).x[0] -ne '0x0000000000000037') { throw 'Recursive sample failed' }
    Write-Output 'NDK functions: both arrays = 18, recursive sum = 55'
    $shared = @('--target=aarch64-linux-android28','-O2','-fno-vectorize','-fno-slp-vectorize',
                '-fno-unroll-loops','-fPIC','-shared','-nostdlib','-Wl,--pack-dyn-relocs=none,-z,defs')
    & "$llvm\clang.exe" @shared '-Wl,-soname,libob.so,--hash-style=gnu' examples/array.c examples/recursive.S examples/records.S examples/globals.S -o build/libob.so
    if ($LASTEXITCODE) { throw 'Cannot build ARM64 guest library' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libplain.so,--hash-style=sysv' examples/array.c -o build/libplain.so
    if ($LASTEXITCODE) { throw 'Cannot build SysV guest library' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libprovider.so' examples/provider.c -o build/libprovider.so
    if ($LASTEXITCODE) { throw 'Cannot build provider' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libconsumer.so' examples/consumer.c build/libprovider.so -o build/libconsumer.so
    if ($LASTEXITCODE) { throw 'Cannot build consumer' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libfacade.so' examples/facade.c build/libconsumer.so build/libprovider.so -o build/libfacade.so
    if ($LASTEXITCODE) { throw 'Cannot build facade' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libinit_base.so,-init,base_init' examples/init_base.c -o build/libinit_base.so
    if ($LASTEXITCODE) { throw 'Cannot build constructor base' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libinit_middle.so' examples/init_middle.c build/libinit_base.so -o build/libinit_middle.so
    if ($LASTEXITCODE) { throw 'Cannot build constructor middle' }
    & "$llvm\clang.exe" @shared '-Wl,-soname,libinit_root.so,-init,root_init' examples/init_root.c build/libinit_middle.so build/libinit_base.so -o build/libinit_root.so
    if ($LASTEXITCODE) { throw 'Cannot build constructor root' }
    & "$llvm\clang.exe" @shared -DWITH_FINI '-Wl,-soname,libfini_base.so,-init,base_init,-fini,base_fini' examples/init_base.c -o build/libfini_base.so
    if ($LASTEXITCODE) { throw 'Cannot build destructor base' }
    & "$llvm\clang.exe" @shared -DWITH_FINI '-Wl,-soname,libfini_middle.so' examples/init_middle.c build/libfini_base.so -o build/libfini_middle.so
    if ($LASTEXITCODE) { throw 'Cannot build destructor middle' }
    & "$llvm\clang.exe" @shared -DWITH_FINI '-Wl,-soname,libfini_root.so,-init,root_init,-fini,root_fini' examples/init_root.c build/libfini_middle.so build/libfini_base.so -o build/libfini_root.so
    if ($LASTEXITCODE) { throw 'Cannot build destructor root' }
    $tls = @('--target=aarch64-linux-android29', '-O2', '-fPIC', '-shared', '-nostdlib',
             '-Wl,--pack-dyn-relocs=none,-z,defs')
    $layouts = [ordered]@{ plain='none'; aps2='android'; relr='relr'; both='android+relr';
                           compat='android+relr,--use-android-relr-tags' }
    foreach ($layout in $layouts.Keys) {
        $dso = "libpacked_$layout.so"
        & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared -nostdlib -fno-unroll-loops `
            "-Wl,-soname,$dso,--pack-dyn-relocs=$($layouts[$layout]),-z,defs" examples/packed.c build/libprovider.so -o "build/$dso"
        if ($LASTEXITCODE) {throw "Cannot build packed relocation fixture $layout"}
    }
    & "$llvm\clang.exe" @tls '-Wl,-soname,libtls_base.so' examples/tls_base.c -o build/libtls_base.so
    if ($LASTEXITCODE) { throw 'Cannot build TLS provider' }
    foreach ($variant in 'root','ie') {
        $model = if ($variant -eq 'ie') { 'initial-exec' } else { 'global-dynamic' }
        & "$llvm\clang.exe" @tls "-ftls-model=$model" "-Wl,-soname,libtls_$variant.so" examples/tls_root.c build/libtls_base.so -o "build/libtls_$variant.so"
        if ($LASTEXITCODE) { throw "Cannot build TLS consumer $variant" }
    }
    & "$llvm\clang.exe" @tls '-Wl,-soname,libtls_zero.so' examples/tls_zero.c -o build/libtls_zero.so
    if ($LASTEXITCODE) { throw 'Cannot build zero-filled TLS library' }
    & "$llvm\clang.exe" @tls '-Wl,-soname,libthreads.so' examples/threads.c -o build/libthreads.so
    if ($LASTEXITCODE) { throw 'Cannot build guest thread library' }
    & "$llvm\clang.exe" @tls -fno-unroll-loops '-Wl,-soname,libhot.so' examples/hotcalls.c -o build/libhot.so
    if ($LASTEXITCODE) { throw 'Cannot build benchmark library' }
    & "$llvm\clang.exe" @tls -fno-unroll-loops -DOB_HOT_BSS '-Wl,-soname,libhot_bss.so' examples/hotcalls.c -o build/libhot_bss.so
    if ($LASTEXITCODE) { throw 'Cannot build benchmark library with BSS' }
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared -fno-builtin '-Wl,-soname,libcrt.so' examples/crt.c -o build/libcrt.so
    if ($LASTEXITCODE) { throw 'Cannot build NDK runtime library' }
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared -fno-builtin '-Wl,-soname,libheap.so' examples/heap.c -o build/libheap.so
    if ($LASTEXITCODE) { throw 'Cannot build ARM64 guest heap library' }
    $protected = @('-D_FORTIFY_SOURCE=2','-fstack-protector-strong')
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared @protected `
        '-Wl,-soname,libfortify.so,--pack-dyn-relocs=android+relr,-z,defs' examples/fortify.c tests/fortify_imports.S -o build/libfortify.so
    if ($LASTEXITCODE) { throw 'Cannot build protected ARM64 library' }
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared @protected `
        '-Wl,-soname,libonce.so,--pack-dyn-relocs=android+relr,-z,defs' examples/once.c -o build/libonce.so
    if ($LASTEXITCODE) { throw 'Cannot build pthread_once library' }
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared @protected `
        '-Wl,-soname,libproperties.so,--pack-dyn-relocs=android+relr,-z,defs' examples/properties.c -o build/libproperties.so
    if ($LASTEXITCODE) { throw 'Cannot build ARM64 property reader' }
    & "$llvm\clang.exe" --target=aarch64-linux-android30 -O2 -fPIC -shared -fno-builtin -fstack-protector-strong `
        '-Wl,-soname,liblogging.so,--pack-dyn-relocs=android+relr,-z,defs' examples/logging.c -llog -o build/liblogging.so
    if ($LASTEXITCODE) { throw 'Cannot build ARM64 log and format samples' }
    & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared -fno-builtin -fstack-protector-strong `
        '-Wl,-soname,libmathcases.so,--pack-dyn-relocs=android+relr,-z,defs' examples/math.c -lm -o build/libmathcases.so
    if ($LASTEXITCODE) { throw 'Cannot build ARM64 math samples' }
    & "$PSScriptRoot\build-codec.ps1" -Llvm $llvm -Output build/libcodec.so
    foreach ($mode in 'default','llsc','lse') {
        $atomicFlags = @(switch ($mode) { 'default' { @() } 'llsc' { '-mno-outline-atomics' } 'lse' { '-march=armv8.1-a+lse' } })
        $atomicName = "libatomic_$mode.so"
        & "$llvm\clang.exe" --target=aarch64-linux-android29 -O2 -fPIC -shared -fno-builtin @atomicFlags "-Wl,-soname,$atomicName" examples/atomics.c -o "build/$atomicName"
        if ($LASTEXITCODE) { throw "Cannot build ARM64 atomic test $mode" }
    }
    & "$llvm\clang.exe" @shared -ffp-contract=off '-Wl,-soname,libabi.so' examples/abi.c examples/float.c -o build/libabi.so
    if ($LASTEXITCODE) { throw 'Cannot build AAPCS64 samples' }
    & "$llvm\clang.exe" @shared -fvectorize '-Wl,-soname,libneon.so' examples/neon.c -o build/libneon.so
    if ($LASTEXITCODE) { throw 'Cannot build NEON samples' }
    & "$llvm\clang.exe" @shared -DSCALAR_ONLY '-Wl,-soname,libscalar.so' examples/neon.c -o build/libscalar.so
    if ($LASTEXITCODE) { throw 'Cannot build scalar comparison' }
    & "$llvm\clang.exe" @tls '-Wl,-soname,libpixels.so' examples/pixels.c -o build/libpixels.so
    if ($LASTEXITCODE) { throw 'Cannot build pixel kernel' }
    & "$llvm\clang.exe" @tls -fno-vectorize -fno-slp-vectorize '-Wl,-soname,libpixels_scalar.so' examples/pixels.c -o build/libpixels_scalar.so
    if ($LASTEXITCODE) { throw 'Cannot build scalar pixel kernel' }
    & "$llvm\clang.exe" @tls '-Wl,-soname,liblarge.so' examples/large.S -o build/liblarge.so
    if ($LASTEXITCODE) { throw 'Cannot build 64 KiB RX sample' }
    & "$llvm\clang.exe" @tls -DOVER_LIMIT '-Wl,-soname,liboversize.so' examples/large.S -o build/liboversize.so
    if ($LASTEXITCODE) { throw 'Cannot build oversized RX sample' }
    & "$llvm\clang.exe" @tls '-Wl,-soname,libpaged.so' examples/paged.S -o build/libpaged.so
    if ($LASTEXITCODE) { throw 'Cannot build paged RX sample' }
    python tests/block_checks.py
    if ($LASTEXITCODE) { throw 'JIT block checks failed' }
    foreach ($variant in 'fpscalar','fpneon','fpfused') {
        $vec = if ($variant -eq 'fpscalar') { '-fno-vectorize' } else { '-fvectorize' }
        $contract = if ($variant -eq 'fpfused') { '-ffp-contract=fast' } else { '-ffp-contract=off' }
        & "$llvm\clang.exe" @shared $vec $contract "-Wl,-soname,lib$variant.so" examples/neon_fp.c -o "build/lib$variant.so"
        if ($LASTEXITCODE) { throw "Cannot build $variant" }
    }
    [IO.File]::WriteAllBytes("$pwd/build/lanes.bin", [byte[]](0..127))
    foreach ($name in 'libob','libplain') {
        $result = & ./build/ob-func.exe "build/$name.so" --symbol transform --data build/values.bin 20000 3 4
        if ($LASTEXITCODE -or ($result | ConvertFrom-Json).x[0] -ne '0x0000000000000012' -or
            ($result | ConvertFrom-Json).data_hex -ne '050000000600000007000000') { throw "ELF test failed: $name" }
    }
    $result = & ./build/ob-func.exe build/libob.so --symbol accumulate_twice --repeat 3 5
    if ($LASTEXITCODE -or ($result | ConvertFrom-Json).x[0] -ne '0x0000000000000018') { throw 'ELF global state failed' }
    Write-Output 'NDK ELF: GNU/SysV transform = 18, relocated counter = 24'
    python tests/elf_checks.py
    if ($LASTEXITCODE) { throw 'ELF boundary tests failed' }
    python tests/packed_checks.py "$llvm\llvm-readelf.exe"
    if ($LASTEXITCODE) { throw 'Compressed relocation tests failed' }
    python tests/link_checks.py
    if ($LASTEXITCODE) { throw 'Dependency tests failed' }
    python tests/apk_checks.py
    if ($LASTEXITCODE) { throw 'APK member checks failed' }
    python tests/init_checks.py
    if ($LASTEXITCODE) { throw 'Constructor tests failed' }
    python tests/fini_checks.py
    if ($LASTEXITCODE) { throw 'Destructor tests failed' }
    python tests/tls_checks.py
    if ($LASTEXITCODE) { throw 'TLS tests failed' }
    & ./build/ob-test.exe --process build
    if ($LASTEXITCODE) { throw 'Guest process tests failed' }
    python tests/runtime_checks.py
    if ($LASTEXITCODE) { throw 'NDK runtime tests failed' }
    & ./build/ob-test.exe --heap build
    if ($LASTEXITCODE) { throw 'Guest heap tests failed' }
    & ./build/ob-test.exe --fortify build
    if ($LASTEXITCODE) { throw 'NDK stack protector and FORTIFY tests failed' }
    & ./build/ob-test.exe --once build
    if ($LASTEXITCODE) { throw 'ARM64 pthread_once tests failed' }
    & ./build/ob-test.exe --math build
    if ($LASTEXITCODE) { throw 'Math import tests failed' }
    & ./build/ob-test.exe --formats build
    if ($LASTEXITCODE) { throw 'Android log and format tests failed' }
    & ./build/ob-test.exe --properties build
    if ($LASTEXITCODE) { throw 'Android property tests failed' }
    & ./build/ob-test.exe --codec build
    if ($LASTEXITCODE) { throw 'ARM64 zlib runtime tests failed' }
    python tests/codec_checks.py
    if ($LASTEXITCODE) { throw 'ARM64 zlib exchange tests failed' }
    python tests/atomic_checks.py
    if ($LASTEXITCODE) { throw 'Atomic tests failed' }
    python tests/abi_checks.py
    if ($LASTEXITCODE) { throw 'Typed call tests failed' }
    python tests/neon_checks.py
    if ($LASTEXITCODE) { throw 'NEON checks failed' }
    python tests/pixels.py
    if ($LASTEXITCODE) { throw 'Pixel checks failed' }
    python tests/vector_fp.py
    if ($LASTEXITCODE) { throw 'FP array checks failed' }
    if ($Oracle) {
        & "$llvm\clang.exe" @shared -ffp-contract=off -fno-optimize-sibling-calls '-Wl,-Bsymbolic-functions,-soname,libabi_caller.so' examples/abi.c examples/float.c tests/abi_caller.c -o build/libabi_caller.so
        if ($LASTEXITCODE) { throw 'Cannot build independent NDK caller' }
        $python = Join-Path $pwd '.lab\venv\Scripts\python.exe'
        & $python tests/oracle.py build/ob-run.exe $llvm --count 256
        if ($LASTEXITCODE) { throw 'Block comparison failed' }
        & $python tests/function_oracle.py
        if ($LASTEXITCODE) { throw 'Function comparison failed' }
        & $python tests/dispatch_oracle.py
        if ($LASTEXITCODE) { throw 'Branch and call comparison failed' }
        & $python tests/integer_oracle.py
        if ($LASTEXITCODE) { throw 'Integer instruction comparison failed' }
        & $python tests/atomic_oracle.py $llvm
        if ($LASTEXITCODE) { throw 'Atomic instruction comparison failed' }
        & $python tests/elf_oracle.py
        if ($LASTEXITCODE) { throw 'ELF comparison failed' }
        & $python tests/paged_oracle.py
        if ($LASTEXITCODE) { throw 'Paged ELF comparison failed' }
        & $python tests/link_oracle.py
        if ($LASTEXITCODE) { throw 'Linked ELF comparison failed' }
        & $python tests/init_oracle.py
        if ($LASTEXITCODE) { throw 'Constructor comparison failed' }
        & $python tests/tls_oracle.py
        if ($LASTEXITCODE) { throw 'TLS comparison failed' }
        & $python tests/abi_oracle.py
        if ($LASTEXITCODE) { throw 'NDK caller comparison failed' }
        & $python tests/neon_checks.py --oracle
        if ($LASTEXITCODE) { throw 'NEON comparison failed' }
        & $python tests/simd_oracle.py
        if ($LASTEXITCODE) { throw 'Integer SIMD comparison failed' }
        & $python tests/pixels.py --oracle
        if ($LASTEXITCODE) { throw 'Pixel comparison failed' }
        & $python tests/vector_fp.py --oracle
        if ($LASTEXITCODE) { throw 'FP array comparison failed' }
        & $python tests/convert_oracle.py
        if ($LASTEXITCODE) { throw 'Scalar integer and fixed-point conversion comparison failed' }
        & $python tests/fpsr_oracle.py
        if ($LASTEXITCODE) { throw 'Floating-point status comparison failed' }
        & $python tests/pair_oracle.py
        if ($LASTEXITCODE) { throw 'Floating-point instruction pair comparison failed' }
        & $python tests/forward_oracle.py
        if ($LASTEXITCODE) { throw 'FP forwarding comparison failed' }
    }
    cmake -S . -B build-android -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake" -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-28 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE) { throw 'Android configuration failed' }
    cmake --build build-android
    if ($LASTEXITCODE) { throw 'Android build failed' }
    & "$llvm\clang.exe" --target=x86_64-linux-android29 -O2 -fno-builtin examples/heap.c tests/heap_reference.c -o build-android/ob-heap-native
    if ($LASTEXITCODE) { throw 'Cannot build native Android allocator reference' }
    & "$llvm\clang.exe" --target=x86_64-linux-android29 -O2 @protected examples/fortify.c tests/fortify_reference.c -o build-android/ob-fortify-native
    if ($LASTEXITCODE) { throw 'Cannot build native Android FORTIFY reference' }
} finally {
    $env:Path = $oldPath
    Pop-Location
}
