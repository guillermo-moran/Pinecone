# Kernarium runtime ABI

`KernariumRuntime.h` contains the Linux declarations used by Pinecone, adapted from
`Kernarium/Runtime/KernariumRuntime.h` in
[imxieyi/Kernarium](https://github.com/imxieyi/Kernarium), revision
`93b26e2c51e10bbdc3281841cf634c44306688dd` (`1.0b15-release`).
Its SPDX license is GPL-2.0-or-later, with the upstream text in [LICENSE](LICENSE).
The bridge and adapted header use the same license. The adapted header keeps
the pinned boot and function-table layouts with reserved fields for unused
options and callbacks. Check offsets and structure sizes against this upstream
header before changing the ABI revision. Runtime API 43 retains the exported getter name
`kernarium_runtime_get_api_v28`.

The bridge implements the runtime loading and console contracts documented by
the pinned `GuestHost/Sources/KernariumRuntimeLoader.mm`. It also blocks SIGALRM
before `main`, as the upstream loader requires, so application threads cannot
receive the native UML kernel's process-directed calibration timer. The block
applies to the process even before a native guest starts.

The runtime framework and its signed kernel carrier are supplied separately.
They remain loaded for the lifetime of the process. Switching runtime binaries
requires a fresh application process.
