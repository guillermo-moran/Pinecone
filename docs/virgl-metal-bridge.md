# VirGL / ANGLE Metal renderer

The custom VirtIO GPU can now accept standard VirGL 3D commands alongside its
existing Alpine paravirtual 2D protocol. The host renderer uses a dedicated
thread, ANGLE GLES contexts explicitly backed by Metal, and virglrenderer's
embedding API. It does not use another emulator or a hypervisor.

## Reused paths

- Existing VirtIO MMIO/PCI transport, queue ordering, resource hazard gate,
  response/fence headers, reset serialization, and interrupts.
- Existing scanout storage, immutable frame publication, dirty comparison,
  GuestDisplaySurface, and UIKit touch input.

The native bridge loads four application-local frameworks: ANGLE GLESv2/EGL,
libepoxy, and virglrenderer. Capabilities are exposed only after successful
renderer initialization. The build automatically embeds a staged framework
set for its platform. The VirtIO transport checks VIRTIO_GPU_F_VIRGL in the
guest driver features before dispatching 3D commands. A 2D guest continues to
use the Pinecone resource path even when a renderer is present. Test a guest
that negotiates 3D through a complete Phosh startup before distributing it.
Earlier 3D stacks produced invalid resource errors and a blank screen.

Implemented protocol operations include capset discovery, context lifecycle,
resource creation/destruction, context resource attachment, guest backing,
2D/3D transfers, command submission, scanout and flush. Context-init timeline
rings, blobs, Venus/Vulkan, EDID and shared host memory are not advertised.
Guest backing uses bounded private snapshots; partial readbacks preserve guest
bytes outside the transferred region. Transfer-from-host uses the normal guest
memory write path so dirty/coherency tracking remains authoritative.

Backing synchronization also covers `TRANSFER3D` and `COPY_TRANSFER3D` packets
embedded in a VirGL submission. Mesa uses these to upload vertex and texture
data after attaching backing. The bridge validates packet boundaries, refreshes
only referenced snapshots before submission, and copies requested readbacks to
guest RAM after completion, preserving untouched backing bytes. Handling only
the separate VirtIO transfer requests left embedded uploads reading zeros and
produced an empty scanout despite successful shader submission.

Submissions currently finish actual host GPU work before the fenced virtqueue
reply. This is conservative synchronous fencing, not an asynchronous or
zero-copy implementation. Scanout-compatible textures are read back and enter
the existing display path. Shader execution is on the host GPU, but copies and
guest framework CPU work remain.

Published frame slots have independent lease bookkeeping. Metal completion
callbacks can release the final display frame owner without acquiring the GPU
device lock. Sharing that lock caused a real simulator deadlock: guest submission
held it while waiting for ANGLE/Metal completion, whose shared completion queue
was blocked releasing a display lease. A regression models this completion
dependency and verifies lease release while a renderer submission is blocked.

## Build on the Mac

Apple's offline Metal compiler component is required:

```sh
xcodebuild -downloadComponent MetalToolchain
sh scripts/graphics/build-renderer-dependencies.sh iphonesimulator
xcodegen generate --spec Apps/iOS/MobileOSHost/project.yml
xcodebuild -project Apps/iOS/MobileOSHost/MobileOSHost.xcodeproj \
  -scheme MobileOSHost -configuration Release \
  -destination 'platform=iOS Simulator,id=EA4C15A7-F725-4321-82FD-70E9F32A7645' \
  -derivedDataPath .build/graphics/PineconeDerivedData \
  CODE_SIGNING_ALLOWED=NO ONLY_ACTIVE_ARCH=YES build
```

Dependencies and isolated Python/Meson/Ninja tools are cached under the ignored
`.build/graphics` directory. No system package installation or Linux builder is
required. The script also accepts `macosx` and `iphoneos`; only the simulator
dependency build has been exercised during this change.

Pinned Apple-compatible dependency sources:

- WebKit ANGLE: `ed78ab6e1a37f4f11583a0bd038f22ec91f3ff10`.
- libepoxy: `bf98587477fe68d07b93319ece7b40a7d0e2eabe`.
- virglrenderer: `71a67414013f120c158729da7f56f29b55bf4f6c`.

`patch-loader-paths.py` makes framework lookup relocatable through `@rpath` and
gates the Apple fork's unused Vulkan proxy behind its explicit enable flag.
Xcode's obsolete libc++ assertion setting is disabled for this dependency
build. Original licenses and revision/patch information accompany embedded
frameworks in `GraphicsNotices`.

## Validation and current evidence

- Full Swift suite after the readback, autorelease, fence, lease and embedded-transfer fixes: 774 tests,
  two skipped, no failures. The real Metal test also passed separately.
- Device regressions cover capsets, context/resource lifetime, malformed and
  overflowing requests, backing RAM bounds, transfer directions, partial
  readback preservation, reset/ID reuse, fenced replies and display publication.
- The native smoke test executes real VirGL commands through ANGLE Metal,
  clears a BGRA texture, verifies returned pixels, uploads a four-color pattern,
  and checks reset/resource reuse. Optimized and UBSan runs passed on the Mac.
- A separate real-Metal XCTest passes through `VirtIOGPUDevice` to the existing
  display snapshot, including shader-driven triangle pixels from vertices
  uploaded from guest RAM by an embedded transfer. It uses locally installed
  UTM graphics libraries as a macOS test dependency only. Its emulator is
  neither loaded nor used.
- Native simulator tests pass BGRA/RGBA round trips with both texture
  orientations, and a separate shader-driven triangle rasterization probe.

Reproduce native smoke with a macOS framework directory:

```sh
sh scripts/run-virgl-metal-smoke.sh FRAMEWORK_DIRECTORY
sh scripts/run-virgl-metal-smoke.sh FRAMEWORK_DIRECTORY --ubsan
sh scripts/run-virgl-metal-smoke.sh .build/graphics/runtime/iphonesimulator \
  --simulator EA4C15A7-F725-4321-82FD-70E9F32A7645
```

`VirGLGPUDeviceTests.testRealMetalCommandsReachExistingGuestDisplaySurface`
uses app-local frameworks or a test directory supplied via `PINECONE_VIRGL_TEST_FRAMEWORKS`. When testing unmodified UTM
frameworks, invoke the built XCTest bundle with `xctest` and set
`DYLD_FRAMEWORK_PATH` to that directory; SwiftPM's test launcher replaces that
variable. The application-local frameworks built here use explicit runpaths.

Runtime counters under `graphics.virtioGPU` include `virglEnabled`,
`virglContexts`, `virglResources`, `virglSubmissions`, and `virglReadbacks`.
The performance report is milestone/interaction driven; check its modification
time before treating it as current. Renderer stderr records actual initialization
and the first successfully completed guest submission. Synthetic rendering
tests measure renderer behavior in isolation.
