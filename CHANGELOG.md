# OpenBridge changelog

## Unreleased · 2.0 Phase 2

- Reuse checked guest windows across narrow data accesses and stack iterators within one dispatch. Defer floating-point environment setup in mixed code.
- Reduce intermediate copies in UTF-16 and modified UTF-8 transfers. Support read-only ART views for eligible long strings and retain one reusable buffer up to 128 KiB per library.
- Test releases, callbacks, concurrent GC requests, pending exceptions, stack boundaries and floating-point state. Add five independent build options and a combined fallback build.
- Publish [paired Android results](benchmarks/PHASE2.md) and [104 transfer cases](benchmarks/phase2/transfers.md) for [205082f](https://github.com/wenjinglabs/openbridge/tree/205082fce46c7bd16024cc081c9311325ea64900).

## Unreleased · 2.0 Phase 1

- Precompute short JNI argument layouts and bootstrap class indexes. Keep checked reference handling and the general ABI path.
- Compile eligible integer functions and bounded loops to register-only entries. Preserve exact instruction budgets and per-process statistics.
- Protect trampoline lifetimes during calls, reentry and unload. Add host and Android regression tests.
- Publish the [design](docs/OPENBRIDGE-2.md), [plan](docs/OPENBRIDGE-2-PLAN.md) and [paired Android results](benchmarks/PHASE1.md) for [9171fb6](https://github.com/wenjinglabs/openbridge/tree/9171fb6b991441265805cc8ce14131aa2f05df26).

## 1.0.0

First public developer release.

- ARM64 interpreter and x86-64 JIT with function calls, bounded execution and a paged translation cache.
- ELF and APK member loading, dynamic linking, TLS, guest heap and runtime adapters.
- Android NativeBridgeItf v8 plugin with JNI callbacks, weak references and primitive array transfers.
- Windows command-line tools, ARM64 fixtures, CTest and optional differential tests.

Only the engine is distributed. See [build instructions](docs/BUILD.md) and [compatibility limits](docs/ARCHITECTURE.md).
