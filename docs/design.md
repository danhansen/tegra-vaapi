# Design for a direct Tegra194 VA-API driver

## Scope and interfaces

Build a headless libva driver for Xavier NX on the custom upstream-based kernel. Keep the driver separate from Go-VOD so stock FFmpeg and other VA-API clients can use it. Use raw Tegra DRM channels for NVDEC, VIC and NVENC. The vendor MMAPI path provides a reference for comparison. Support is established per profile, bit depth, surface layout and entry point by the [acceptance plan](acceptance.md). Surface formats and file-container formats are separate concerns. FFmpeg still handles demuxing, muxing, audio and application-level retries.

Use C++17 and CMake. Start with a synchronous submission model with one outstanding job per engine session. Preserve the option to pipeline jobs by keeping submission resources tied to a job and a completion fence. Only benchmark and introduce queue depth once the single-job contract is correct.

## Components

- **libva entry points** validate the ABI, resolve IDs to retained objects, and translate errors to VAStatus. Keep callback wrappers small. Build against libva's backend headers and explicitly populate the supported vtable functions. Derive the device from libva's DRM state and verify the Tegra driver and target SoC.
- **Codec translation** converts VA picture, slice, matrix and misc-control records to engine jobs. The engine and transport types carry surface views and plain values. They do not refer to VA IDs or libva buffer types. Keep the translation per codec, since the required syntax and reference ordering differ.
- **DRM device and submission** wraps GEM, DMA-BUF imports and exports, channel mappings, command gathers, relocations, syncpoints, completion fences and status. Isolate syscall handling so host tests can verify the exact requests and cleanup when fake ioctls fail.
- **Engine sessions** own the channel-local scratch space, codec reference state and firmware selection. NVDEC selects the correct method and picture structure for each codec. VIC implements VA processing with negotiated formats and color semantics. NVENC owns encoded output and hardware status, with client-facing coded-buffer management in libva.
- **Capabilities** use one set of profile and entry-point records for discovery and validation. Distinguish hardware detection, an implemented translation and a hardware-qualified combination. Expose only combinations satisfying all three.

## VA object model and lifetimes

| Object | Owns | Strong references during use | When to release |
|---|---|---|---|
| Display | DRM file descriptor duplicate, immutable device capability data, object registry | Every created object has access to the display's device | After stopping new calls and retiring or quarantining outstanding work |
| Config | Profile, entry point and validated attributes | Context keeps an immutable snapshot | Remove its ID at destroy. Context uses the snapshot through teardown |
| Context | Dimensions, codec or processing state, engine session, current picture | Active picture holds target, parameter buffers and references. Committed jobs hold every backing object they use | Invalidate the ID immediately. Finish or fail in-flight work before tearing down session references |
| Surface | Layout, access policy, backing storage and readiness/error state | Pictures hold the target and decoded references. Video processing and encoding hold input surfaces through completion | Invalidate the ID at destroy. GEM handle and internal storage remain live while retained by jobs, images or exports |
| Buffer | Validated element count and size, plus typed byte storage or coded storage | Picture submission retains immutable input data. Coded buffers retain the packet and its segment list through map/unmap | Drop the public handle at destroy. Preserve a backing allocation until all operations retaining it finish |
| Image | Format, offsets, pitches and owned backing or a retained surface view | A derived image retains backing and obeys surface synchronization | Destroy releases the image and its associated buffer handle without freeing independently retained backing |

Use typed registries with checked IDs. Prevent a stale ID from resolving to a replacement object. An invalid ID or incorrect type returns the relevant VA error. Use checked addition, multiplication and conversions before mapping hardware buffers or interpreting codec parameters. Validate each buffer's size, element count, context association and ordering before copying. Catch exceptions at each C ABI boundary and translate allocation failure separately. Creation either publishes fully initialized objects or cleans up everything allocated for the call. Partial arrays never leak.

A context is idle between pictures. BeginPicture validates and retains its target. RenderPicture may be called repeatedly and accumulates validated data in the active picture. EndPicture validates completeness, constructs and submits the job, and returns the context to idle. A failure before submission clears the picture without publishing it. A failure after successful submission marks the affected output as failed or pending recovery, preserving all in-flight resources. Keep decoder reference pictures alive through their final dependent job. Never share picture or reference state between VA contexts.

## Memory and surfaces

Store one layout with fourcc, DRM modifier, visible and allocation geometry, plane pitches and offsets, and object sizes. Surface IDs reference storage through this description. Keep creation attributes, export descriptors, derived images and command relocations consistent with it. File descriptors, GEM handles, CPU mappings, channel mappings and fences have distinct owners. An exported descriptor transfers its own close-on-exec FD to the caller and keeps the allocation alive through the kernel's reference. A successful import takes its own allocation reference without closing the caller's descriptor.

For each import, validate plane/object counts, ranges and pitch arithmetic, alignment, recognized modifier and permitted use. Start with linear NV12 and add validated 10- and 12-bit and block-linear layouts. Validate both decode reference layout and displayed output layout where they differ. Only advertise a linear CPU view of a layout we can actually map. Perform explicit VIC conversion to a compatible layout when required. Never reinterpret a different storage layout or narrow sample depth silently. A correct staged path can qualify separately from DMA-BUF zero-copy.

Map each object into the relevant engine channel with the permissions the job needs. Keep mapping lifetime nested inside channel and storage lifetime. Hold submitted command/config, output and scratch storage until the job retires, including after client cancellation. For CPU access to DMA-BUF storage, use the required begin/end synchronization and honor decoder, processing and encoder fences. Validate actual transfer behavior with checksum tests and record all copies in benchmarks.

## Gather construction and completion

Open NVDEC, VIC or NVENC via the public channel interface using the selected engine class. Read the returned hardware version and pair it with verified SoC and firmware evidence before selecting an engine layout. Allocate command storage, configuration, working surfaces, codec scratch space and status buffers with the verified sizes and alignments. Keep method encodings and firmware structures centralized with provenance and size/offset assertions.

A job builder owns bounds-checked words, relocation records and mapping references. It applies checked offset and shift conversions for every address. Store relocations separately from opcode fields. Emit an explicit completion syncpoint or DRM output syncobj and use the returned completion value. Import a dependency fence for cross-engine consumers or wait before taking a synchronous consumer path. Fence completion establishes when work finished. Hardware status establishes whether it succeeded. Verify bytes written and status before publishing a surface or coded buffer.

Use a monotonic deadline for waits. On timeout, reject further submissions to the affected session. Keep outstanding storage live until the completion fence signals or kernel teardown provides evidence that DMA is finished. Quarantine unresolved resources without reassigning them to another job. Never retry a submit solely because its wait timed out. Use a fresh session for recovery after teardown, with diagnostics for engine, operation, phase and error.

## Concurrency

The registry lock protects IDs and association only. Release it before taking an object lock, executing an ioctl or waiting. Use a short per-context lock for picture and session state. A surface retains a small readiness state with its job reference and completion status. Engine session submission is serialized by its own lock. Exclusive access covers writes to scratch, config and gather storage until completion with the single-job model. If later using asynchronous retirement, give each in-flight job separate writable storage. Avoid lock inversion by publishing completion outside the engine lock and never calling the registry from a fence wait. Use a consistent ID order for any locks taken on more than one surface.

Display termination blocks new calls, retires sessions, and releases state after outstanding calls drop their references. Make resource creation and teardown idempotent at each acquisition boundary. Exercise races with separate contexts, independent surfaces, export, map and destroy, and under failed submissions. Follow libva's cross-context threading contract.

## Parameterization

- **Decode** select firmware configuration by codec, version, profile and matrix/slice data. Translate references, picture order, field layout and bit depth explicitly. Maintain a per-context reference map with consistent lifetimes across changes. Match the returned layout and crop to the actual frame. Preserve timing and color information the client passes through the pipeline.
- **VIC** validate source and destination rectangle and format pairs, pitch and color properties. Map full/limited range, matrix and rotation independently. Expose scaling and rotation after frame comparisons. Tone mapping can remain on CPU through Go-VOD's existing path. VA-to-OpenCL interop is optional and cannot be inferred from DMA-BUF support.
- **Encode** negotiate H.264 profiles, level, surface input, IDR/GOP behavior, reference limits and supported rate-control modes. Distinguish bitrate and constant QP. Seed the direct path with trace-confirmed parameters. Emit consistent SPS/PPS, honor keyframe requests and verify packet bytes and frame order. Advertise packed headers, B-frames, slice layout and additional codecs only after implementing and validating their semantics. Implement coded buffer readiness and segment lifetime before advertising encode.
- **App policy** Go-VOD still chooses fallback, starts or seeks rendition workers, and handles HTTP and HLS publication. Keep the existing production path available during qualification. Measure startup and seek behavior before considering deployment.

## Implementation order

1. Record the MMAPI traces and map public ABI declarations to observed values. Inventory the local kernel, engine classes and firmware. Establish a minimal direct job on both codec engines using generated inputs.
2. Implement the DRM transport and typed object/lifetime model with hardware-free tests and an injectable ioctl boundary. Implement fence, timeout and teardown behavior before adding pipe depth.
3. Add VA display and surface lifecycles, download/upload, and one VIC operation. Prove data layout and synchronization independently with known patterns.
4. Add direct NVDEC H.264 and direct NVENC H.264 to the VA frontend, then validate a connected decode, scale and encode graph. Use a single-context oracle first and test concurrency before adding profiles.
5. Build out the codec/profile matrix with differential checks. For each failed case, record the first divergence and source of the limitation. Add additional layouts or codec translation when evidence supports them.
6. Run Go-VOD integration and mixed workload tests, report coverage and blockers, and iterate until every acceptance row has evidence.
