# OpenBridge 1.0.0

First public developer release.

- ARM64 interpreter and x86-64 JIT with function calls, bounded execution and a paged translation cache.
- ELF and APK member loading, dynamic linking, TLS, guest heap and runtime adapters.
- Android NativeBridgeItf v8 plugin with JNI callbacks, weak references and primitive array transfers.
- Windows command-line tools, ARM64 fixtures, CTest and optional differential tests.

Only the engine is distributed. See [build instructions](docs/BUILD.md) and [compatibility limits](docs/ARCHITECTURE.md).
