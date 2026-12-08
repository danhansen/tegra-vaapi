# Design for a direct Tegra194 VA-API driver

## Scope and interfaces

Build a headless libva driver for Xavier NX on the custom upstream-based kernel. Keep the driver separate from Go-VOD so stock FFmpeg and other VA-API clients can use it. Use raw Tegra DRM channels for NVDEC, VIC and NVENC. The vendor MMAPI path provides a reference for comparison. Support is established per profile, bit depth, surface layout and entry point by the [acceptance plan](acceptance.md). Surface formats and file-container formats are separate concerns. FFmpeg still handles demuxing, muxing, audio and application-level retries.

Use C++17 and CMake. Keep one in-flight hardware job per session initially, with bounded software queues for immutable pictures. The VA frontend queues at EndPicture and returns without waiting for hardware. The worker submits, waits and publishes completion. VA synchronization, surface queries and coded-buffer maps observe that completion. Poll or caller timeout leaves a pending job healthy. Only benchmark and introduce hardware queue depth once the single-job contract is correct.

## Components

- **libva entry points** validate the ABI, resolve IDs to retained objects, and translate errors to VAStatus. Keep callback wrappers small. Build against libva's backend headers and explicitly populate the supported vtable functions. Derive the device from libva's DRM state and verify the Tegra driver and target SoC.
- **Codec translation** converts VA picture, slice, matrix and misc-control records to engine jobs. The engine and transport types carry surface views and plain values. They do not refer to VA IDs or libva buffer types. Keep the translation per codec, since the required syntax and reference ordering differ.
- **DRM device and submission** wraps GEM, DMA-BUF imports and exports, channel mappings, command gathers, relocations, syncpoints, completion fences and status. Isolate syscall handling so host tests can verify the exact requests and cleanup when fake ioctls fail.
- **Engine sessions** own the channel-local scratch space, codec reference state and firmware selection. NVDEC selects the correct method and picture structure for each codec. VIC implements VA processing with negotiated formats and color semantics. NVENC owns encoded output and hardware status, with client-facing coded-buffer management in libva.
- **Capabilities** use one set of profile and entry-point records for discovery and validation. Distinguish hardware detection, an implemented translation and a hardware-qualified combination. Expose only combinations satisfying all three.

## Client compatibility and kernel synchronization

Keep picture submission asynchronous at the VA boundary and
hold job references independently of the public object IDs.
FFmpeg releases its parameter buffers immediately after
submission. Mesa's surface wait retains the codec and releases
the driver lock before waiting. The coded buffer and the
surface have separate synchronization purposes, including
when several encodes read one input surface. [FFmpeg parameter buffer lifetime](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vaapi_encode.c#L568) · [Mesa surface synchronization](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/frontends/va/surface.c#L115)

Use the DMA-BUF read or write access flags for a CPU mapping
when its direction is known. Keep the backing reservation and
fence checks separate from cache synchronization. AMDGPU
publishes per-object completion fences through DMA reservations.
The running Xavier submit path supports explicit syncobjs and
retains the submitted mappings. A live VIC probe on Xavier
observed the PRIME read dependency change from ready to pending
after attaching the engine's sync-file, for both native GEM
and NvMap imports. The normal VIC wait and readback then passed.
The installed Xavier kernel supports absolute syncpoint waits
as Tegra submit commands. An internal handoff can use a
driver-owned syncpoint and the threshold returned by a
successful producer submission on the same Host1x instance.
It must retain the producer's syncpoint until the consumer
retires. The patched input-syncobj path is a separate way
to translate compatible fences for external consumers. A
numeric wait carries completion ordering. Codec status and
error propagation still need separate checks. On this kernel,
the output syncobj is backed by the same numeric threshold.
The sync-file timer can report its own timeout. Neither interface
reports a VIC firmware result when that threshold is reached.
The [kernel source audit](references.md#vic-completion-and-retirement-on-the-installed-host1x)
records the distinction between threshold, cancellation and
kernel reference release. [DMA-BUF CPU access](https://docs.kernel.org/driver-api/dma-buf.html#c.dma_buf_sync) · [AMDGPU reservation fences](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_cs.c#L1275)

Intel i915 uses hardware semaphore waits for compatible
engine dependencies. It keeps software fence handling for
external chains when hardware waiting would lose failure
metadata. AMDGPU commonly attaches reservation fences as job
dependencies for its scheduler. Use a hardware wait only
where the dependency, its lifetime and its failure policy
are known. [Tegra syncpoint submit command](https://github.com/torvalds/linux/blob/master/include/uapi/drm/tegra_drm.h#L802-L826) · [Intel i915 semaphore policy](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/i915/i915_request.c#L1123-L1172) · [AMDGPU job dependencies](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/amd/amdgpu/amdgpu_sync.c#L403-L428)

For direct CPU mapping, first qualify a retained derived image
on a compatible single-object linear surface with its true
offsets and pitches. Confirm the buffer remains valid for the
mapped interval and that image destruction releases the
reservation. FFmpeg probes the mapping per frames pool.
Keep the image-copy path available for layouts that need it.
For direct PRIME export, keep the existing projection for
incompatible modifiers and verify the consumer's synchronization
before changing export timing. [Mesa derived images](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/frontends/va/image.c#L252) · [FFmpeg mapping probe](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavutil/hwcontext_vaapi.c#L627) · [libva PRIME export contract](https://github.com/intel/libva/blob/master/va/va.h#L3962)

Direct image mapping requires a layout that stays eligible
across surface reuse. FFmpeg caches the result from one probe
per frames pool. A driver-owned surface may acquire tiled codec
storage later. A future first implementation should qualify
homogeneous, single-object linear imports with known consumers.
Its lifetime tests must cover mapping reservations, aliasing
through separate imports, transfers to other surfaces, mapped
teardown, and invalidation of tiled codec state on CPU writes.
FFmpeg's ordinary read mapping uses the staged path even
when derivation is available. [FFmpeg mapping implementation](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavutil/hwcontext_vaapi.c#L801-L850) · [libva image ownership and derivation](https://github.com/intel/libva/blob/master/va/va.h#L4638-L4667)

## VA object model and lifetimes

| Object | Owns | Strong references during use | When to release |
|---|---|---|---|
| Display | DRM file reference, immutable device capability data, object registry | Every created object has access to the display's device | After stopping new calls and retiring or quarantining outstanding work |
| Config | Profile, entry point and validated attributes | Context keeps an immutable snapshot | Remove its ID at destroy. Context uses the snapshot through teardown |
| Context | Dimensions, codec or processing state, engine session, current picture | Active picture holds target, parameter buffers and references. Committed jobs hold every backing object they use | Invalidate the ID immediately. Finish or fail in-flight work before tearing down session references |
| Surface | Layout, access policy, backing storage and readiness/error state | Pictures hold the target and decoded references. Video processing and encoding hold input surfaces through completion | Invalidate the ID at destroy. GEM handle and internal storage remain live while retained by jobs, images or exports |
| Buffer | Validated element count and size, plus typed byte storage or coded storage | Picture submission retains immutable input data. Coded buffers retain the packet and its segment list through map/unmap | Drop the public handle at destroy. Preserve a backing allocation until all operations retaining it finish |
| Image | Format, offsets, pitches and owned backing or a retained surface view | A derived image retains backing and obeys surface synchronization | Destroy releases the image and its associated buffer handle without freeing independently retained backing |

Use typed registries with checked IDs. Prevent a stale ID from resolving to a replacement object. An invalid ID or incorrect type returns the relevant VA error. Use checked addition, multiplication and conversions before mapping hardware buffers or interpreting codec parameters. Validate each buffer's size, element count, context association and ordering before copying. Catch exceptions at each C ABI boundary and translate allocation failure separately. Creation either publishes fully initialized objects or cleans up everything allocated for the call. Partial arrays never leak.

A context is idle between pictures. BeginPicture validates and retains its target. RenderPicture may be called repeatedly and accumulates validated data in the active picture, including split slices across calls. Deep-copy supported nested VPP fields such as rectangles, filter and reference arrays and HDR metadata, and replace object IDs with retained objects. EndPicture validates completeness, queues an immutable job, and returns the context to idle. Queue admission never waits on hardware. Surface sync covers all operations accessing that surface, and coded-buffer sync covers its specific encode. A failure before submission clears the picture without publishing it. A failure after successful submission marks the affected output as failed or pending recovery, preserving all in-flight resources. Keep decoder reference pictures alive through their final dependent job. Never share picture or reference state between VA contexts.

## Memory and surfaces

Store one layout with fourcc, DRM modifier, visible and allocation geometry, plane pitches and offsets, and object sizes. Surface IDs reference storage through this description. Keep creation attributes, export descriptors, derived images and command relocations consistent with it. Driver-owned block-linear surfaces track the requested layout without allocating storage at creation. A matching decoded frame can supply its native backing directly. For other writes or exports, allocate storage when the operation first needs it. File descriptors, GEM handles, CPU mappings, channel mappings and fences have distinct owners. An exported descriptor transfers its own close-on-exec FD to the caller and keeps the allocation alive through the kernel's reference. VA clients must synchronize before external reads and before returning control after writes. Export alone does not transfer readiness. A successful import takes its own allocation reference without closing the caller's descriptor.

GEM handles belong to the underlying DRM open file description.
Use `F_DUPFD_QUERY` to share one backing registry between
displays initialized from duplicate descriptors. Keep independent
opens separate. If the query is unavailable, reopen the render
node through the supplied descriptor to obtain a separate file
description. After the last backing reference expires, a concurrent
import waits for that registry entry to retire and its GEM handle
to close before importing again.

The per-process DMA-BUF registry also shares the access state
across separate DRM files by buffer identity. When the last
wrapper of an unusable DMA-BUF leaves, retain its identity and
failure state without holding a file descriptor or GEM allocation.
The driver image stays resident across libva reloads to preserve
these records. The registry retains up to 256 retired failures.
At capacity it rejects new external identities while existing
healthy registrations can still be used.

On Xavier, try the R36 NvMap IOVMM heap first when the process can
open `/dev/nvmap`. Physically scattered pages receive contiguous engine
addresses through the IOMMU. Use zeroed write-combined buffers with the
NVIDIA video-conversion tag for ordinary allocations and prefer a
cacheable buffer for CPU readback. Export the DMA-Buf and import it into
the same Tegra DRM file. Keep the GEM handle, CPU mapping, and descriptor
alive with the buffer. The NvMap allocator handle is transient, and
PRIME and channel mappings retain their own kernel references. Native
GEM creation covers unavailable or failed NvMap allocation or import.

Imported buffers use the same backing reservations and fence
lifetimes as native GEM buffers. A CPU mapping begins and ends
DMA-buf CPU access while it holds the reservation.
VIC configuration and VA image transfer code check the handoff
before proceeding or reporting success. An unchecked destructor
still marks the backing unusable if the handoff fails. Constructing
a channel relocation range checks that the backing remains usable. A failed end
poisons the backing so another job cannot submit it. [Linux DMA-buf CPU access](https://docs.kernel.org/driver-api/dma-buf.html) · [NVIDIA NvBufSurface tags](https://docs.nvidia.com/jetson/archives/r35.6.0/ApiReference/group__ds__aaa.html)

For linear NV12, P010 and P012 PRIME2 imports, resolve each plane through
its descriptor's object index. Check byte pitches and offsets against
the corresponding object's size. Two-object surfaces retain both
GEM references and each plane's own byte pitch. The VIC mappings
retain both output objects and both input objects until the fence.
A failed or ambiguous submit poisons all participating backings.
Reject an import that describes the same GEM twice, and reject VIC
operations where a source object aliases either output object.
Re-export uses a fresh descriptor per object and preserves the
original plane offsets and pitches in both layer representations.
VA image transfers reserve both backing objects during CPU access.
Video encode gathers split inputs into contiguous linear staging via
VIC before the existing codec upload. Decode and reconstruction keep
private tiled storage. They can project completed pictures to a
linear DMA-BUF through read-only export or into a caller-imported
destination. A single-object import receives the detile directly at
its plane offsets. A split destination receives a VIC copy from a
linear staging image. The worker keeps the codec reconstruction
private and signals surface and coded-buffer completion only after
the copy finishes. On a projection error the picture is unavailable
for prediction and the decode session or encoder prediction chain
requires recovery. External access to imported codec targets must
respect VA synchronization and the codec's reference lifetime.

The native PRIME2 path accepts the uncompressed Xavier sector order,
8-row GOB generation and generic page kind (`s=1`, `g=0`, `k=0xfe`).
It requires one object, zero luma offset, matching plane pitches and
a block-aligned chroma offset. Validate the GOB-rounded sizes of both
planes before mapping. The imported object retains this geometry and
modifier through re-export. Image transfer, VPP and codec jobs use
VIC when converting between this storage and pitch-linear staging.
Internal reference buffers and DRM PRIME2 objects keep independent
lifetimes. [Linux DRM modifier definitions](https://kernel.googlesource.com/pub/scm/linux/kernel/git/torvalds/linux/+/master/include/uapi/drm/drm_fourcc.h)

A caller allocating driver-owned NV12, P010 or P012 surfaces may opt into
native storage with `VASurfaceAttribDRMFormatModifiers`. The driver
selects a supported modifier from each surface's list. When an AVC
or HEVC decode produces a fresh GEM with matching visible geometry,
format and modifier, publish that GEM as the surface's native storage.
This path needs no VIC work. If geometry or modifier differs, convert
through VIC into a newly allocated tiled buffer with the selected
modifier. CPU writes and VPP also publish replacement allocations for
this surface type to protect any retained decode references or
exports. New exports are read-only snapshots. A client exports each
new picture and can keep previous descriptors after the VA ID is
reused or destroyed. Imported native objects keep stable identity and
are updated in place under their existing fence and synchronization
contract.

For each import, validate plane/object counts, ranges and pitch arithmetic, alignment, recognized modifier and permitted use. Start with linear NV12 and add validated 10- and 12-bit and block-linear layouts. Validate both decode reference layout and displayed output layout where they differ. Only advertise a linear CPU view of a layout we can actually map. Perform explicit VIC conversion to a compatible layout when required. Never reinterpret a different storage layout or narrow sample depth silently. A correct staged path can qualify separately from DMA-BUF zero-copy.

Map each object into the relevant engine channel with the permissions the job needs. Keep mapping lifetime nested inside channel and storage lifetime. Hold submitted command/config, output and scratch storage until the job retires, including after client cancellation. For CPU access to DMA-BUF storage, use the required begin/end synchronization and honor decoder, processing and encoder fences. Validate actual transfer behavior with checksum tests and record all copies in benchmarks.

### Queued AVC decode to VideoProc

After a successful progressive AVC submission, the display
worker can prepare its immediate queued NV12 VideoProc
consumer on the same device. The consumer must read this
decode destination and write a separate private linear
surface. Tiled imports, color conversion, transforms and
field or MVC decode use the regular worker path. The VIC
gather has an absolute wait on the actual NVDEC threshold.
Before publishing either result, the worker checks VIC
retirement and NVDEC firmware status. The prepared output
is then used by its original FIFO job.

The selector takes a brief look at the queue with the
display mutex held. Allocation and both engine operations
run outside that lock. A definite VPP error is owned by its
queued VPP job when the decoded backing is still healthy.
After ambiguous submission, the existing VIC poison and
retention rules apply and the job is not replayed.

### Encoder-oriented scaling output

VIC can scale tiled NV12 directly into the NVENC input
layout. The 1280×720 to 854×480 probe matches the staged
VIC scaler and encoder upload across the entire tiled
allocation. The stock FFmpeg 9.0.2 VA VPP output pool
carries the VA format and dimensions and supplies no
encoder usage hint. A client can request the prepared
layout with exactly `VPP_WRITE | ENCODER` on a private NV12
destination. Explicit modifiers, imported surfaces and
unsupported transforms use their existing paths. The
driver uses ordinary linear storage for a PRIME export of
this prepared surface, and that exported storage becomes
authoritative for future reads and writes. Reusing an
unexported prepared surface keeps its initialized padding.
NVENC checks the visible geometry, layout, plane offsets,
pitches and extent before using the allocation directly.
The companion FFmpeg patch exposes the request as the
optional `scale_vaapi` filter parameter `encoder_output=1`.
It supplies the usage bits when creating a VPP output
pool. Clients can leave the hint unset for other chains.
[FFmpeg VPP pool construction](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavfilter/vaapi_vpp.c#L176-L213) · [libva surface usage hints](https://github.com/intel/libva/blob/master/va/va.h#L1746-L1762)

### R36 ownership across decode and encode

In the ordinary H.264 VA path, NVDEC allocates a private
tiled GEM for its output. The allocator prefers an NvMap
IOVMM allocation imported through PRIME, with native Tegra GEM
as fallback. Caller-imported PRIME surfaces retain their own
DMA-BUF reference. The NVDEC job owns the output and its write
mapping until the fence and status are checked. The VA surface
then owns the decoded backing. Later decoder jobs retain any
reference surfaces they use. The H.264 decoder's slot lookup
is weak and does not own pixel storage.

An admitted encode job retains its source VA surface. For
same-size progressive AVC, VIC can convert the decoded
tiling directly into the encoder workspace in one job.
NVDEC and NVENC use different GOB heights and chroma
offsets. The one-pass copy supports the top-left visible
rectangle inside a macroblock-padded decode allocation.
Cropped UHD modes that need explicit coded-area padding
still prepare that padding through the linear route.
Already-linear and incompatible sources use the existing
preparation paths.
If the caller runs VA VideoProc scaling, the scaled surface
is the encoder's source. NVENC
maps the encoder input for reading, writes its own
reconstruction and coded output, and validates its status.
The original decoded GEM can stay alive through the VA job
or other picture references while NVENC reads its private
input allocation.

In the shipped external R36 source
`068f5522ef784bc77bc8cf09ea8dafb2d1fa0670`, both media paths
pin without the optional Host1x BO cache.
`drivers/gpu/drm/tegra/uapi.c` passes `NULL` directly to
`host1x_bo_pin()` for an ordinary channel map.
`drivers/gpu/host1x/context.c` also passes `NULL` when mapping
or reactivating a memory-context buffer. The context maintains
its own mapping list. The display-plane path is a separate
caller of the optional BO cache.

A channel mapping has separate references from its channel
table and the jobs that use it. The VA worker waits and later
drops its job's surface owners. Each userspace channel
mapping destructor issues `CHANNEL_UNMAP`, which erases the
table entry and drops its reference. Channel close drops any
remaining entries. CDMA retirement drops the Host1x job and
the Tegra job's release callback drops its mapping references.
The final mapping put unpins the BO or unmaps the memory
context, then drops its BO reference. Final GEM release
releases the import or backing. `vaDestroySurfaces` removes
each public ID. Pending jobs, other picture owners or an
external PRIME descriptor can still hold the storage. Final
userspace buffer destruction unmaps CPU storage, closes the
GEM handle and closes the retained DMA-BUF descriptor.

This source audit leaves the upstream BO-cache redesign off
the VA-API critical path. The live inventory checks retirement
of exported worker DMA-BUFs after ordinary exit. It does not
measure every internal GEM or channel mapping or qualify
cleanup after unresolved work. [Upstream BO-cache redesign](https://github.com/torvalds/linux/commit/3cbf5e3c46e66d9b3b6b91099bb720c6cb1be3bc) · [Upstream lifetime follow-up](https://github.com/torvalds/linux/commit/266cddf7bd0f6c79b6c0633aef742a22bf70265b)

## Gather construction and completion

Open NVDEC, VIC or NVENC via the public channel interface using the selected engine class. Read the returned hardware version and pair it with verified SoC and firmware evidence before selecting an engine layout. Allocate command storage, configuration, working surfaces, codec scratch space and status buffers with the verified sizes and alignments. Keep method encodings and firmware structures centralized with provenance and size/offset assertions.

A job builder owns bounds-checked words, relocation records and mapping references. It applies checked offset and shift conversions for every address. Store relocations separately from opcode fields. Allocate a completion syncpoint and emit the matching engine-done increment(s) in the gather and submit record. Use the returned threshold. An optional DRM output syncobj receives the same completion fence for sharing. Import a dependency fence for cross-engine consumers or wait before taking a synchronous consumer path. Fence completion establishes when work finished. Hardware status establishes whether it succeeded. Verify bytes written and status before publishing a surface or coded buffer.

Separate caller polling and timeouts from the worker watchdog. Use a monotonic deadline for waits. On timeout, reject further submissions to the affected session. Keep outstanding storage live until the completion fence signals or kernel teardown provides evidence that DMA is finished. Quarantine unresolved resources without reassigning them to another job. Never retry an ambiguous submit. If the kernel can fail after enqueuing or when copying results to userspace, preserve the original job resources until retirement is proved. Bound the total resources quarantined across failed sessions. Use a fresh session for recovery after teardown, with diagnostics for engine, operation, phase and error.

## Concurrency

Each object registry holds the public ID association and returns a
strong reference from lookup. The display metadata mutex serializes
picture assembly, queue admission, dependency state and publication.
The display worker releases it while submitting and waiting on an
engine. It serializes the hardware jobs in its display queue, while
separate displays or FFmpeg processes can submit concurrently.
Synchronous image transfers release the metadata mutex after marking
the surface busy. A readback mutex protects the reusable staging GEM,
and the VIC session mutex orders readback and worker submissions.

A GEM backing takes one exclusive, nonblocking reservation per CPU
map or participating engine job, including read-only uses. Reimports
of the same DMA-BUF on the same DRM device resolve to a shared backing
and reservation. Because reservation conflicts return busy, taking
several reservations cannot deadlock across surfaces. A job retains
its objects and mappings across the fence. An unresolved submission
poisons the affected reservations. Synchronization across external
DMA-BUF users follows the import and export contract.

The callback admission lock protects entry and display lifetime.
Termination detaches the public driver state, waits for admitted calls,
and joins the display worker before destroying the DRM device. Test
races among separate contexts, export, map and destroy during both
ordinary completion and failure.

## Parameterization

- **Decode** select firmware configuration by codec, version, profile and matrix/slice data. Translate references, picture order, field layout and bit depth explicitly. Maintain a per-context reference map with consistent lifetimes across changes. Match the returned layout and crop to the actual frame. Keep container presentation timestamps and FFmpeg side data in the application layer. Preserve color and order at the boundaries represented by VA picture state, surface processing properties and bitstream VUI.
- **VIC** validate source and destination rectangles, pixel-format pairs,
  byte pitches and color properties. Same-color P010 and P012 inputs can
  reduce to NV12 in the same VIC job that scales or detiles the image.
  Program source and output plane geometry independently and preserve the
  physical UV byte order when changing selectors. This depth conversion
  preserves the source range and color interpretation. VA rotation and
  mirroring use the VIC output transform. Program canvas and plane geometry
  in pre-transpose coordinates. Convert VA's post-rotation mirror to the
  appropriate VIC pre-transpose axis. Keep the chroma sample grid centered
  during transforms. The same job can process tiled decoder storage or
  linear split-plane imports. Go-VOD can request `transpose_vaapi`
  through its existing transcode setting. If it tone maps on the CPU,
  it uploads the resulting SDR frame before native rotation. VA-to-OpenCL
  interop requires its own qualification.
- **Encode** negotiate H.264 profiles, level, surface input, IDR/GOP behavior, reference limits and supported rate-control modes. Distinguish bitrate and constant QP. Seed the direct path with trace-confirmed parameters. Emit consistent SPS/PPS, honor keyframe requests and verify packet bytes and frame order. Advertise packed headers, B-frames, slice layout and additional codecs only after implementing and validating their semantics. Implement coded buffer readiness and segment lifetime before advertising encode.
- **App policy** Go-VOD still chooses fallback, starts or seeks rendition workers, and handles HTTP and HLS publication. Keep the existing production path available during qualification. Measure startup and seek behavior before considering deployment.

## VA encoder job contract

Use the vendor-derived block-linear VIC upload for pitch-linear input. The encode worker owns the intermediate tiled backing until NVENC has verified completion. The display queue retains the input surface, reconstruction target, per-context encoder session, and coded buffer independently of their public IDs. Keep the tiled upload private to the worker across the VIC-to-NVENC handoff. A decode backing with a different tile layout needs conversion or an independently qualified direct binding. Each job reserves the reconstruction destination before submission and publishes it only after checking the relevant format and completion status.

Represent coded output as a stable segment descriptor and separately owned immutable payload. Its state transitions from empty to queued to complete or failed. Coded buffer maps and `vaSyncBuffer` wait on that specific job. The source surface can also track encoder reads for `vaSyncSurface` callers. Buffer readiness applies to both the actual hardware VCL interval and software-generated headers. Validate their combined size against the client's coded capacity before publishing anything. An overflow produces an explicit result with no truncated packet. A caller that destroys a queued buffer retires the public ID, while the job retains its allocation and still respects the DMA lifetime. Reuse an output buffer only after the current packet is complete and all maps have been released.

Validate profile-level limits, frame cadence, format, packed-header negotiation, slice controls, and reference semantics at the VA boundary. Keep SPS and PPS fields consistent with the firmware picture setup. The AVC and HEVC paths support I/P pictures and reordered GOPs for the qualified profiles. The current VA encoder uses one slice per picture. The acceptance matrix records which profiles can use CQP, CBR, VBR and B pictures, together with coded-buffer lifetime, upload, reconstruction and software decode evidence.


The native HEVC SPS carries sample aspect ratio, neutral chroma
and optional timing supplied in the VA sequence buffer. The VA
frontend validates Extended_SAR and timing and copies normalized
metadata into the queued job. A context can carry its last
sequence across pictures. An IDR may publish new VUI. An inter
picture supplying a sequence must match its current VUI. Explicit
VUI timing is independent of the VA misc frame-rate parameter
that drives firmware rate control. When VUI is omitted, the
encoder derives timing from its configured rate.
[VA HEVC sequence parameters](https://intel.github.io/libva/va__enc__hevc_8h_source.html)


HEVC access-unit delimiters and prefix SEI are negotiated through
packed raw data and the miscellaneous-header compatibility flag.
The frontend accepts legacy SEI-only buffers as well. Normalize
Annex B start codes and emulation prevention, validate the NAL
layer and payload structure, and cap the complete prefix at
8 KiB per access unit. The current SEI types are registered
ITU-T T.35 user data, mastering display colour volume, and
content light level information. The queued picture owns the
validated bytes. The encoder assembles AUD, native VPS/SPS/PPS
when present, prefix SEI, and then the firmware's VCL NAL.
[libva HEVC packed-header types](https://intel.github.io/libva/va__enc__hevc_8h_source.html)


For 4:2:0 HEVC I/P VBR, the VA client may request a 16×16
minimum CU and a 32×32 maximum CU with deblocking enabled,
zero filter offsets, and CU QP deltas at depth zero. This
selects the paired coding and filter settings captured from the
vendor fast preset. The encoder emits matching SPS and PPS.
The mode is fixed for a prediction chain, and an IDR can
create a new encoder after a mode change. Existing queued jobs
and retained reconstructions keep their own geometry and
backing allocations.


The 16×16-minimum-CU CQP mode uses the vendor constant-QP
sequence with deblocking enabled and CU QP deltas disabled.
The SPS signals two decoded picture slots and an RPS with one
used picture at POC −1. Each P picture uses that SPS RPS with
one active L0 reference. The VA frontend checks that the
requested reference is the immediately preceding picture.
The configured intra period is fixed until the next IDR, and
the slice QP is programmed for each picture.

HEVC 4:4:4 lossless encoding uses the same single-SPS-reference
prediction structure with transform bypass enabled. The VA
client requests the 16×16 minimum CU mode, CQP, and the minimum
legal slice QP of 0 at 8 bits or −12 at 10 bits. The firmware
stores that quantizer in signed fields. The coded-buffer status
reports zero for lossless, while the slice and completion checks
use the signed QP. Lossless reserves six bytes per coded CTU
pixel for the VCL packet. The VA buffer limit uses the same
padded dimensions and leaves additional space for headers.
Switching bypass mode requires an IDR.

The HEVC encoder generates parameter sets for its own programmed
syntax and emits them at the random-access picture. Packed sequence
negotiation requires exact coded geometry and matching
entropy and reconstruction tools. In particular, the CU QP delta
enable and depth determine when CABAC reads delta symbols, and
the deblocking flags affect reference samples. Differences in those
settings require matching firmware behavior. Once the coded-picture
semantics agree, slice-header translation can address representation
differences such as POC width and how the same reference set is
signalled. MP4 muxers that infer their configuration from the first
packet can use the native output, including delayed fragmented MP4.

For compatible no-delta CQP I/P parameter sets, the slice-only
translator copies the original SAO and loop-filter flags, widens
the POC field, writes the same POC −1 reference inline, and
rebases the QP delta to the client PPS. It creates a new nonzero
byte-alignment byte, then appends the original escaped CABAC
suffix. The diagnostic gate checks the active parameter tools
and contiguous nonwrapping POCs before using this translator.

The optional `TEGRA_EXPERIMENTAL_HEVC_PACKED_CQP` build mode
advertises packed sequence and raw headers for Main and Main10
with one L0 reference and CQP I/P encoding. It is off by default.
The VA frontend parses the client's VPS, SPS and PPS and checks
their coding tools, visible and coded dimensions, depth, level,
and initial QP against the active encode configuration before
queuing. It retains the accepted parameter sets in an immutable
snapshot shared with the queued picture. A changed snapshot
requires an IDR. The encoder emits the original packed parameter
sets on the IDR and translates each completed slice before
publishing its access unit and reconstruction.

For P010 pictures requiring bottom padding, the encoder copies
and extends both planes directly in the linear staging surface.
The copy repeats a complete Cb/Cr pair at the right edge and
the last row of each plane at the bottom. CPU access ends before
the existing block-linear conversion consumes the staging surface.
[FFmpeg HEVC header construction](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/hw_base_encode_h265.c)

### HEVC reconstruction ownership

The encoder owns physical mapping slots and returns an immutable reconstruction facade for each completed picture. The facade retains both GEMs and the native per-plane geometry. It offers synchronous VIC detiling without releasing either backing to its caller. A physical slot is reusable only after its weak reference to the published facade expires. If a client still retains the facade, allocate a new candidate pair and leave the previous pair untouched.

Allocate and map a replacement before changing the committed slot. Keep it alive through submission, and reserve the tiled input, both output planes, and both reference planes until completion. After an ambiguous submit or wait, poison the participating data backings and retire the workspace. Publish a candidate only after checking completion and constructing the access unit and its reconstruction facade. Failed preparation leaves the previous reference and ME parity in place.

A VA reconstruction surface will retain the facade for its own picture generation. A queued reader must also retain that facade until its VIC job finishes. Use the coded extent for full reconstruction readback and the explicit visible rectangle when cropping. Main10 uses independent luma and chroma pitches in its native backing. A linear target still has standard P010 packing.

## NVDEC completion evidence

Each NVDEC submission clears its private 56-byte status record
before queuing the job. A reached Host1x threshold with missing
or incomplete picture status leaves an H.264, HEVC or VP9 job
unresolved. These decoders require a credible picture count or
an explicit firmware error. When completion remains unresolved
they keep their pending buffers and mappings through context
teardown, poison participating references, and reject further
submission in that decoder. A completed VIC copy does not
establish the producer's picture status. The codec's count,
macroblock error, firmware error and slice error checks determine
whether the decoded picture and any dependent output can be published. A written
error report does not authorize publication or reference refresh.
VP9 can discard the broken prediction chain and recover with an
independently initialized intra picture after a completed error.

The syncpoint threshold remains a wrapping 32-bit counter. Kernel
job cleanup releases its own mapping references independently of
userspace's handle lifetimes. The fake DRM regression injects
ambiguous acceptance and timeout before firmware status arrives,
as well as a reached threshold with an empty status record. It
checks the behavior of the normal C++ decoder entry points.
[Linux Tegra submit and job release](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/tegra/submit.c) · [Host1x syncpoint wait](https://github.com/torvalds/linux/blob/master/drivers/gpu/host1x/syncpt.c)

## Progressive H.264 decode geometry at 4K

The VA-API Constrained Baseline, Main and High paths accept
progressive 4:2:0 AVC through a coded extent of 3840×2176.
The field-coded and MVC paths retain their 1920×1088 limit.
The same macroblock, pitch and GOB calculations apply through
4K. For 3840×2160, MBHIST uses 25,088 bytes, HISTORY uses
127,488 bytes and each COLOC slot uses 2,088,960 bytes. The
bitstream crop and the VA surface's coded layout continue to
determine the coordinates of visible readback.

## H.264 MBAFF frame pictures

H.264 frame pictures in a sequence with frame_mbs_only clear round
coded height to two macroblock rows. Program the SPS frame flag and
the MBAFF picture bit independently. Reinitialize the backing
geometry at the next IDR when the SPS frame flag changes. Keep
frame-picture POC, per-frame counts and the existing NV12 tiled
allocation. VIC reads the woven frame, then applies the requested
visible crop.

The firmware DPB has 16 entries and NVDEC has a separate seventeenth
reconstruction slot. For MBAFF, keep each active reference in the same
firmware DPB entry across successive pictures, even when the client
reorders references or drops an earlier entry. Temporal B prediction
depends on that stable assignment. Assign newly retained references
to unused entries while preserving their original reconstruction and
co-located motion slots. Publish the entry plan only after the same
completion and status checks that publish the reconstruction slots.


## H.264 PAFF field pairs

Reuse the VA field reservation used by MPEG-2. H.264 derives pairing from
the same context and surface, opposite parity, and identical frame number.
Copy each field's slice stream and retain its own reference generations.
The two VA EndPicture calls enqueue one output generation. A client can
release its input buffers after each call. Any reference to the destination
in the second field must name the first field's parity and requires the
first field to be a reference.

The first field selects a reconstruction and co-located slot. Complete it
before issuing the second job with the same buffer and slot, the opposite
field selector and the second-field bit. Use a half-frame macroblock status
count for each submission. The output GEM uses woven NV12, with VIC readback
as a single frame. Keep each DPB entry stable across both fields and across
frame/field switches. Preserve each reference's field parity and coding
structure. The completed pair can be published as a reference after both
jobs succeed. If the second submission fails, retire the pair, withhold the
surface and require a new IDR before prediction resumes.

## H.264 two-view MVC transport

A two-view NVDEC session submits the base and dependent views in
access-unit order, using application 3 and the ordinary H.264
setup and synchronization methods. Validate NAL type 20's MVC
extension, view identifier and reference bit on the dependent
picture. Reserve one physical reconstruction and co-located motion
slot per picture. Retain the other view's live temporal backings
across the current submission, even when those surfaces are absent
from the current firmware DPB.

The dependent picture carries picture-local inter-view reference
arrays for list 0 and list 1. Each entry is a DPB index. The same base
picture can occupy two DPB entries for the two lists and must map
to one retained backing. Validate those entries against the base
picture of the current access unit. Keep the current base backing
eligible for cross-view prediction even when it is outside the
temporal reference set. An IDR starts a new two-view sequence.
The direct transport publishes each view as its own NV12 output
after its own fence and status check.

The VA driver exposes Stereo High through VLD and accepts ordinary
H.264 picture, matrix and slice buffers. It derives the dependent
view ID from the MVC NAL and retains referenced surface generations
as in ordinary H.264. The decode worker distinguishes temporal
references from the current base view using the generation's
published view ID. It creates the firmware inter-view aliases for
the slice reference lists that include the base backing. Both
pictures use the same context with separate destination surfaces.
A base-only client can submit consecutive base pictures. Skipping
the dependent view drops its temporal reference set on the next
successful base submission. A dependent-only output client still
submits base pictures for cross-view prediction and downloads only
the dependent surfaces.
[GStreamer H.264 VA translation](https://github.com/GStreamer/gstreamer-vaapi/blob/master/gst-libs/gst/vaapi/gstvaapidecoder_h264.c)

## HEVC state required for inter pictures

The first HEVC transport uses one dedicated decode context and retains a common filter object and 17 colocated-motion slots. The filter offsets refer to one address space and must be checked with their complete spans. Publish output only after the HEVC-specific counters and firmware status pass. A failed or ambiguous submission prevents this session from reusing scratch. A reached fence with an explicit firmware error or a full picture count allows retirement of the per-picture mappings while the decoder still requires a fresh random-access session. Keep the mappings and poison participating reference backings when submission or completion is ambiguous. The validated P010 NVDEC and VIC bindings distinguish the firmware stride in samples from the byte extent of the GEM planes.

For HEVC, retain the VA slice parameters and complete NAL payloads
until EndPicture. Check monotonic CTB start addresses, the final
slice flag, a common NAL type and identical reference-picture
sets across the independent slices. The firmware parses the
Annex B boundaries itself. Submit one contiguous access unit
and one decode job per picture, with no separate slice-offset
buffer. A dependent segment must follow an earlier segment of the
same picture and inherit its slice type and reference set. The VA
metadata verifies the dependency bit and address. Only independent
headers supply reference-list fields. The firmware receives the PPS
dependency setting and performs wavefront and entropy continuation
in the same picture job. FFmpeg replaces its VA context when a new
sequence needs different geometry or color properties. Keep each context's
reference generations separate and return visible samples with
the frame's original range metadata.

For tiled HEVC, derive the CTB widths and heights from the VA
arrays and infer the final row and column from the coded extent.
Validate the complete partition before constructing a raster
to tile-scan map. Compare independent slice starts in tile-scan
order. The firmware tile table contains a pair of little-endian
16-bit width and height values per tile in tile-row order.
Read the SPS POC-LSB width from the VA picture and use the full
client POC for retained references and for checks across wraps.

HEVC CRA pictures set the firmware random-access flag while
retaining their POC and an independent intra payload. During
continuous decoding keep the unused reconstructed anchors in
the CRA's short-term set so later RASL pictures can reference
them. After a seek FFmpeg can supply nonresident placeholders
for the unused pre-seek pictures. Skip only unused placeholders
and require a resident backing for each active predictor.
FFmpeg suppresses undecodable leading pictures at random-access
startup and applies accurate seek trimming before readback.

For inter pictures, assign stable hardware slots to retained decoded pictures and their matching colocated-motion data. Resolve each VA reference list through its `ReferenceFrames` record and the committed hardware slot. Do not use a VA list index as a hardware slot. Preserve per-picture POC and snapshot all referenced backing generations while queueing. Resolve valid fallback bindings for unused firmware slots from measured behavior. Track the RPS bit span in the escaped input separately from the VA slice-data byte offset and emulation-prevention count. The Main/Main10 capture shows that the driver-parsed HEVC skip field is zero on the first IDR and nonzero on inter pictures. The validation gate for VA capability advertisement must include regular P/B playback, coded/reference order, and native Main10 readback. [Tegra HEVC parser and RPS submission reference](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328564.html)

For HEVC long-term references selected from the SPS, libva provides
the resolved DPB and effective slice lists. It carries the SPS
table count without its POC and use flags. Resolve the inline
references first, then infer the active SPS list positions from
the VA lists and coded L0/L1 modifiers across independent slices.
Assign positions using those constraints and the signaled POC
cycles together. Entries unused by the lists still have to fit
their cycles. The search is bounded by the 15-entry DPB and caches
failed assignments. Program the resulting default tables and let
the firmware apply the coded per-slice modifiers.

## Initial MV-HEVC transport

The first two-layer pair uses the same decode channel and scratch
workspace for a base IDR followed by its dependent CRA P picture.
Both pictures have POC zero. The inter-layer reference is identified
by the base picture ID and its committed backing. The dependent
picture gets a separate destination and motion slot. Prepare both
slice headers before submitting the first picture. The initial
transport accepts one enhancement slice with one active L0 reference
and no temporal reference.

The candidate packs the public v2 multiview word separately from
the temporal reference count. It binds the base planes read-only
for the dependent job and uses a separate writable destination.
The diagnostic caller verifies the completed base before submitting
the dependent picture. The driver keeps the prepared dependent
packet and the committed base backing while the caller reads the
base through VIC. Either the caller submits the prepared dependent
job once or it destroys the workspace. An unresolved job stays
pinned through teardown. The initial slot assignments and inter-layer
list fields pass the [live first-pair check](references.md#live-first-apple-mv-hevc-pair-on-xavier).
The separate temporal sequence path must preserve layer identity
when the two layers share POC values.

## Paired VA worker publication

An opted-in stereo context uses the same FIFO and surface lifetime
rules as the existing VA decoders. A paired job owns both output
surfaces and every temporal surface generation it names. Assign
both picture IDs and mark both destinations pending on queue
admission. The worker waits for both destinations and all retained
references to be available. It validates the retained resident
generations before passing the pair to NVDEC.

Publication is atomic at the VA worker boundary. Both surfaces are
published after both completions. A failed dependent picture
reports the error on both stereo destinations and requires a new
random-access pair. Each eye has its own reference IDs in the shared
decoder. The context stays in its selected single-layer or stereo
mode, preventing reference reuse across the two submission paths.
The stereo worker accepts private P010 surfaces. An opt-in driver
exports a versioned submission function through libva's
`vaGetLibFunc` discovery. It copies both Annex B slices and the
standard VA picture and scaling records before queueing. The
same-access-unit inter-layer reference is the submitted base
destination. Each eye's input metadata carries only its temporal
references. V1 covers progressive Main10 4:2:0 with inline
short-term RPS and one slice per eye. The default build preserves
the normal VA entry point and export set.

## VP9 segmentation map ownership

The session keeps two writable map buffers and a dedicated buffer for
zero IDs. For a normal segmented picture, use the committed map as
the input and the other writable map as the destination. A picture
that updates the map promotes its destination after its fence,
firmware status and entropy commit pass. A picture without a map
update leaves the previous map selected. A key or error-resilient
picture uses the separately cleared zero map. Preserve the previous
map until that picture succeeds. This permits an allocation or
validation failure to leave the preceding decode chain intact.
Each map has 32 bytes per coded superblock, rounded to a page.

After a reached fence, require a firmware error or a picture-count
total within the coded bounds before retiring the submitted job.
A record containing only statistics leaves the output, map buffers
and scratch retained and poisons participating reference backings.
The VA decoder then requires context replacement. After a confirmed
picture error the existing context can accept an independent keyframe.

The read and write bindings at methods `0x5c8` and `0x5cc` use the
vendor-observed read-write channel permissions. The zero buffer
never holds the committed map and can be cleared after the preceding
fence before presenting it as reset input. Persist the segment
feature table and tree and prediction probabilities with the coded
picture state. VP9 entropy context selection does not select a
segment map or feature table. Native setup replay and software-pixel
comparison are separate acceptance checks. [VP9 segmentation process](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [Public Tegra VP9 implementation](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328562.html)

## VP9 for VA clients

Stock FFmpeg sends a single complete coded packet in an
all-data VP9 slice buffer. This includes the uncompressed header.
Both VA input and decoder assembly cap a compressed frame at 16 MiB
less the 4 KiB NVDEC read padding. The stream buffer grows on demand.
It automatically splits superframes and presents show-existing
pictures by taking a reference to an already decoded VA surface.
The VA worker therefore needs a one-coded-picture entry point
that retains its destination generation even when the picture is
hidden. The IVF packet interface suppresses hidden presentations
and can emit several presentations from one packet.
[FFmpeg packet dispatch](https://github.com/FFmpeg/FFmpeg/blob/n9.0.2/libavcodec/vp9.c#L1498-L1565) · [FFmpeg VA buffers](https://ffmpeg.org/doxygen/trunk/vaapi__vp9_8c_source.html)

The frontend collects VA picture parameters, slice parameters and
data with the existing buffer ownership rules. Retain the active VA
surface generations when receiving the picture parameters. Queue
admission rejects a generation changed since that call. At execution
the worker checks that each retained generation is resident and that
its immutable reconstruction matches the decoder's committed slot.
The worker checks the coded header and its normalized VA fields before
submitting to NVDEC. FFmpeg sends the effective intra context number,
and its VA interpolation enumeration swaps selectors 0 and 1.
[FFmpeg parameter mapping](https://ffmpeg.org/doxygen/trunk/vaapi__vp9_8c_source.html)

The session publishes a tiled generation for every successfully
decoded picture, including hidden ones. The read-only facade supports
NV12, P010 and P012 downloads through 7680×4320 for decode. VPP
regions and encoder input use their own geometry limits. A failed picture,
including one skipped after a failed dependency, invalidates the VA
prediction chain until a key picture. An ambiguous submission stays
quarantined for the life of its decode stream.

For an inter-frame size change, FFmpeg can destroy the old context and
retain decoded surfaces in its reference slots. The VA context owns
its target extent and can attach to one prediction stream. The stream
holds the decoder, bitstream reference slots, entropy contexts and
scratch. Queued jobs and the scheduled generations of their VP9
surfaces retain the stream. A new context may attach through its
inter-picture references after the previous context detaches. All
active references must belong to the same stream and pass the existing
generation and committed-slot checks. The metadata mutex serializes
attachment and generation changes. The worker processes the queued
pictures in order, including jobs admitted before detachment.

For constant coded sizes, accept even widths from 320 through 3840
and even heights from 240 through 2160. Allocate the tiled picture at
the sample byte width rounded up to a 64-byte pitch. Align the luma
allocation height to 128 rows and align the chroma offset to 128 KiB.
The control and filter regions use height rounded to 64 rows. The tile
table describes each tile's extent in raster order, using superblock
boundaries derived from the VP9 header. The fixed-size geometry does
not select a tile layout. Stock clients can request any VP9 tile grid
within the supported extent.

For Profile 0 and 2, the workspace tracks the largest coded width
and height since the preceding intra picture. If an inter picture
exceeds either dimension, allocate the larger scratch before queuing
its NVDEC submission. The previous submission has fenced, and the
size-change flag disables previous motion-vector reuse. Keep decoder
probability state and retain each active reference's immutable
backing through the new submission.

Program the coded width, height and sample pitch independently for
every reference and output. Retained references use their actual
backing pitches, including surfaces allocated before growth. A
reconstruction's luma and chroma addresses bind independently. Size
its planes and choose its chroma offset using the coded height, and
give VIC the visible extent. This permits smaller allocations after
a resize even while scratch retains the larger capacity. Check the
scale ratios for all three bound references. [NVIDIA VP9 picture record](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)
On any coded size change, start with the zero segment map and retain
the parsed segment feature parameters. If the resized picture updates
the map, commit its destination after successful decode so the next
picture can use it. Presenting a show-existing picture leaves the
coded size and segment map unchanged. [VP9 compute_image_size semantics](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf#page=72)

The experimental profiles require a target surface with the coded
dimensions. Accept the frame as one all-data buffer or assemble
ordered BEGIN, MIDDLE and END parameter/data pairs. The first buffer
includes the uncompressed header and can specify a control-partition
offset. Continuations contribute only their declared data ranges.
Bound the aggregate to the same frame allocation as a single buffer
and queue work only after the last fragment. The public VA slice
contract also permits omitting the uncompressed header. That case
requires translation from VA's derived quantization and filter
parameters and remains in the acceptance matrix. [libva VP9 decode interface](https://github.com/intel/libva/blob/master/va/va_dec_vp9.h)

### VA surface completion and prediction failures

Surface synchronization, status queries and dependency checks use
the same result for a completed generation. A surface keeps its own
stored result. Backing poison makes an otherwise successful
generation unusable, including when a VIC readback fails outside
the display worker. The worker propagates a failed dependency to
the queued destination without replacing any input's own result.
A rendering query reports the pending work without exposing an
older generation's failure. Keep that older result for FIFO
consumers until the replacement generation completes.

Queue admission keeps strong references to surface objects and
captures their scheduled generation IDs. Removing a public surface
ID prevents new admissions through it. The admitted jobs continue
to own their surfaces until execution and release the references
when they complete. For VP9, a skipped picture invalidates the
prediction chain even when a later picture only names unaffected
slots. A known completed error permits key-frame recovery.

## VP8 packet and firmware setup

VP8 separates its uncompressed tag from the arithmetic-coded
control partition. The parser bounds the control partition before
reading its segmentation, loop-filter, quantizer and refresh fields.
It uses the token count to read the external 24-bit length table
and bounds each partition, including the last partition whose
length is implicit. Keep the original bytes and size words when
constructing the firmware input. Its byte zero is the start of
the control partition, following a 10-byte key or 3-byte inter
prefix. The VA slice's first partition count describes the control
bytes remaining after VA client parsing. It cannot supply the
complete control partition length from the packet tag.
[VP8 packet specification](https://datatracker.ietf.org/doc/html/rfc6386) · [Libva VP8 slice interface](https://github.com/intel/libva/blob/master/va/va_dec_vp8.h)

The isolated C5B0 transport packs a 192-byte picture record from
the public struct and the published Tegra example. It binds
GOLDEN, ALTREF, LAST and current in that physical order. Its
writable setup includes the firmware return field. For the next logical reference map, apply the ALTREF
copy before the GOLDEN copy, then refresh the signalled slots
with the current picture. Keep the old logical references alive
until the picture finishes successfully. Hidden pictures update
reference state and suppress presentation. Use a persistent
19,200-byte probability area with a 1,228-byte seed and 512
history bytes per macroblock column. Both regions share a
writable GEM and keep separate relocation offsets. The host
reseeds and clears history on key pictures and preserves opaque
state on inter pictures. This leaves frame-local entropy behavior
to firmware. A completed error clears the prediction chain and
requires a key. A missing status write or ambiguous fence pins
the submitted allocations and poisons participating references.

The transport uses the GPU sector relocation on every picture
plane and a two-GOB block height. It requires the common status
word to report the expected number of 16×16 macroblocks. For
even coded widths from 48 through 4096 and even heights from 16
through 4096, align the coded dimensions to 16 pixels for the
firmware. The byte pitch aligns to 64 and the firmware pitch
fields count 16-byte units. Chroma starts at the next 128 KiB
boundary after the aligned luma plane. Its VIC descriptor uses the
same pitch and block height. Use the coded extent for visible
readback. A VP8 key picture may replace the workspace when the
extent changes. The VP8 display-scale bits remain separate from
the coded extent.
[Published Tegra VP8 implementation](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328565.html) · [libvpx reference commits](https://github.com/webmproject/libvpx/blob/main/vp8/decoder/onyxd_if.c#L204-L239)

### VP8 for VA clients

Stock FFmpeg removes the uncompressed tag before passing its
all-data VP8 slice. The slice still carries the complete Boolean
control partition and the token length table. Recover the control
length by adding the application-reported remaining control bytes
to the macroblock bit offset rounded up to bytes. Require the
19-bit VP8 size limit, verify each active token length against
the original packet and ignore inactive partition entries.
Retain VA's compact probability and quantization records only
for shape and duplication checks. The hardware decodes the
original control data and keeps its own writable state.
[FFmpeg VP8 VA callback](https://ffmpeg.org/doxygen/trunk/vaapi__vp8_8c_source.html)

The worker binds GOLDEN, ALTREF and LAST to the caller's
resident VA generations in that order. The raw-packet decoder
tracks its own logical slots, while VA uses references supplied
by the caller. The immutable output retains its channel mapping
so a still-live client surface can be passed after the raw
reference map has advanced. Hold every submitted reference
through completion or unresolved teardown. Publish any
successful destination regardless of hidden presentation.
VA input omits the visibility and key-frame scaling bits.
The VA worker handles ordering and failed dependencies as for
VP9.

The experimental VP8 profile remains off by default. For a
blocked-submit smoke run, use the tracing observer and a kernel
filter inherited by FFmpeg. The filter denies both legacy and
current Tegra submits regardless of argument structure size.
The gate verifies denial on an invalid descriptor before it
opens the decoder and checks that stock FFmpeg reaches a VP8
gather. Live acceptance uses the separate pixel and engine-count
mode.

## MPEG-2 picture submission

The frame-picture path takes picture parameters, quantization
matrices and complete start-coded slices from the VA client. Read the matrix
weights in zigzag order and place them in raster order for firmware. Bound
slice sizes, reject embedded start codes in an already-delimited slice,
and validate ordered offsets before creating mappings. The firmware input
contains only the slices plus two observed eight-byte sequence-end records.
Slice offsets point to the start of the prefix. Use the validated visible
extent, macroblock geometry and pitch in the picture record.

For the first 320×240 progressive gate, the vendor uses application 1 and
control 0x2051, with a 320-byte luma and chroma pitch and sector-stored
TBL GOB_16 output. Bind setup at 0x404, the guarded coded stream at 0x408,
the slice offsets at 0x410, histogram scratch at 0x420 and status at 0x424.
The observed setup and stream mappings are read-only. Offsets, scratch,
status and picture mappings are read-write. The luma and chroma planes
of each progressive reference share one backing. Align frame width and
height to macroblocks for the firmware record, while keeping the visible
dimensions in the surface. Use a 64-byte pitch alignment, 16-GOB plane
height alignment and 128 KiB plane allocation alignment. Size the slice
table for a macroblock per entry and round the row count up to an even
number for the final padded slice row of an interlaced sequence. Round
the allocation to a page. Firmware status counts the macroblocks in the
frame extent. The stream buffer
covers the macroblock-rounded area in 512 KiB chunks with a 1.5 MiB
minimum, plus one page of read-ahead space. These rules reproduce the
captured backing sizes through 1080p.
The distinct firmware picture slots are current, forward and backward,
using the luma/chroma method pairs 0x430/0x474, 0x434/0x478 and
0x438/0x47c. An extent change requires an I picture and newly sized
scratch. A retained same-channel anchor from a previous geometry
cannot restart prediction at that geometry.

Pin both referenced surface generations through decode completion.
An available reference can stand in for unused bindings, as observed on
the first I picture and P pictures. A later I picture can start an open
GOP with B pictures that still reference the preceding P picture.
Preserve both anchors where the client supplies them. Publish the output
only after a confirmed fence and status with valid decoded macroblocks
and no firmware error. Keep command buffers, scratch and reference mappings
pinned on uncertain completion. Compare presentation output in display
order even though the surface references and command submissions use decode
order.

Frame-coded interlace uses the same allocation, references and VIC readback
as progressive frames. Pass picture coding flags through to NVDEC and request
its woven output with zero field offsets. The vendor chose separate field
offsets and a different GOB selector on the same fixture. An independent
software oracle qualifies the samples from the woven layout.

For separately coded fields the direct decoder validates both inputs before
submitting either. A pair has the same MPEG-2 geometry and opposite parity.
I/P pairs are valid and use the first I field's frame dependencies. Permit
I/I, P/P and B/B pairs with the corresponding anchor rules. The two jobs
use one output backing and one session lock. Firmware receives field
structure, plus the second-field bit on the second job, and writes each
field into its rows of the woven backing. Validate both fences and status
reports before publishing the assembled surface or allowing it to become
an anchor. A second-field failure requires a new intra picture.

VA uses the picture parameters' first-field flag to retain one pending
field per context. At the first EndPicture, the context takes ownership
of the copied parameters, slices and reference generations and reserves
the destination. The destination reports rendering and sync returns
surface busy until the matching second field is supplied. A competing
context cannot reuse the surface. The second EndPicture validates parity,
coding types, destination identity and reference generations, then
queues both hardware jobs as one surface generation. I/P pairs use the
destination's first field for the P field. Aborting the pair or destroying
the context or surface releases the retained data. An abandoned surface
reports decode error until a new operation replaces it.

### MPEG-1 direct decode

MPEG-1 shares the progressive transport and output allocation. It selects
MPEG-1 in the control word and uses the picture header's forward and
backward motion codes and full-pel flags. The two axes of each direction
share a code. An unused direction may have code zero. Track codec identity
with each reference and require an I picture when switching codecs. Retain
the same fence, status and error recovery rules as MPEG-2.

Stock FFmpeg has no MPEG-1 VA acceleration entry point in the pinned
build. The direct probe supports the codec independently of the MPEG-2
VA profile. [NVIDIA MPEG-1/2 picture fields](https://developer.nvidia.com/docs/drive/drive-os/archives/6.0.4/linux/sdk/api_reference/structNvMediaPictureInfoMPEG1Or2.html) · [Published Tegra MPEG-1/2 command draft](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328558.html)

### MPEG-2 for VA clients

`TEGRA_EXPERIMENTAL_MPEG2` exposes progressive and interlaced MPEG-2 Main
frame pictures with NV12 surfaces and even visible dimensions from 320×240
through 1920×1080. The frontend accepts explicit luma intra and non-intra
matrices, and identical
chroma weights when the client supplies them. The sequence-level
progressive flag is outside the VA picture interface. Validate the
start prefix, bounded slice ranges, macroblock positions, quantizer
and actual slice-header bit length. Order slices across all render
calls. Coalesce complete slices into the firmware stream at EndPicture.

Retain both surface objects and scheduled generations when accepting
references. Check the generations again at enqueue and when the
worker resolves their resident backings. I pictures have no required
anchor, P pictures require a forward anchor, and B pictures require
both. Reject incomplete pairs, partial slices and separate chroma matrices
before submitting a job. Trim a trailing MPEG-2 sequence-end code from the
last slice before adding the firmware end records.

## VC-1 Advanced and Main

VC-1 uses the same three surface bindings and anchor lifetime as
the MPEG transport. Submit codec application 2 with its own
picture structure, slice offsets, motion data, history, histogram,
and picture scratch buffers. Use woven block-linear NV12
with 64-byte pitch alignment and a two-GOB block height. Program the first
coded byte after a four-byte alignment word. Slice offsets are
relative to the coded payload. Send one frame start code, preserve
slice start codes and append the paired end records.

The VA frontend restores the VC-1 start codes removed by its
client and retains the compressed headers. The firmware derives
the picture and bitplanes directly from those bytes. The driver
accepts VA bitplane buffers for client compatibility while using
the coded bitplanes in the original payload. Validate the NVDEC
status and frame macroblock count before an output can become a
reference. Main uses its own sequence flags and
firmware profile value. WMV3 packets are container-delimited and
can contain byte sequences that would look like Advanced start
codes. Frame their raw payloads without rescanning for slices.
Simple and Main share the firmware profile value and packet
framing. The VA sequence still uses the specific profile declared
at context creation. The direct backend starts a new workspace
and requires an I picture when the profile changes.

Advanced interlaced sequences can submit frame-coded pictures or
two separately coded fields. For field coding, hold the first
VA field and its reference generations without submitting or
publishing a surface. The second field must match the destination,
field order and field types in the coded first header. Submit the
two fields in order under one decoder lock. Both write into the
same woven allocation. The first starts with marker 0x0d and the
second with 0x0c. Firmware reports a full-frame macroblock count
for each field job. The completed pair produces one VIC readback.
An I/P pair can predict its second field from the first in the
shared destination. A failed second job invalidates the pair and
requires an intra restart.

For Advanced range mapping, allocate two extra tiled display
planes only when an entry point enables mapping. Keep the unscaled
reconstruction as the prediction reference. NVDEC's transform
writes the display planes in the same submission and VIC combines
the selected planes in one readback. A chroma-only request also
enables the firmware luma transform because Xavier rejects the
chroma flag on its own. VIC reads unscaled reference luma in that
case and combines it with the mapped chroma. Both fields must
agree on their coefficients. Their two jobs share the same raw
and display allocations.

Main range reduction enables the sequence syntax bit on every
picture in the sequence. The firmware parses the per-picture
flag and retains the reconstructed samples in their coding
range. It converts a reference when the current picture and
anchor use different ranges. Only a range-reduced picture
needs separate display planes. The display transform expands
both components by a factor of two around 128 while the
original reference stays resident.

BI pictures are intra coded and disposable. They carry no
prediction references of their own and cannot become anchors or
reset the decoder after a failed reference picture. For
field pictures, validate both VA field types against the
compressed FPTYPE. A mixed B/BI pair keeps only the B field's
two anchor generations. After both field jobs complete, publish
the woven backing once and keep it out of the reference set.
[VC-1 VA buffer interface](https://intel.github.io/libva/va_8h_source.html) · [NVIDIA VC-1 picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)

## MPEG-4 Part 2 picture submission

For progressive 4:2:0 MPEG-4 Part 2, accept even geometries from
160×120 through 1920×1080. The VA context and the VOP parameters
use the visible extent. Firmware setup uses coded dimensions
rounded to macroblocks and the aligned storage pitch. VIC crops
the padded reconstruction to the visible extent. Compute the
compressed input capacity from that same validated geometry.
The board-qualified native path uses GOB_16 for both profiles
throughout the tested range.

The firmware takes a complete VOP with its start code and two eight-byte
sequence-end records. The layer header supplies visible geometry, time
increment width, resynchronization mode and quantization matrices. It
does not enter the submitted VOP stream. Compute B-picture distance from
the previous reference and the interval between both references using
VOP timestamps across time-base changes. Keep the earlier and later
reference generations through the fence and display B pictures before
the later anchor. The captured progressive setup repeats these distances
in both firmware slots.

On the first 320×240 Simple and Advanced Simple cases, the vendor uses
application 4 and control 0x2054. Setup and coded input are read-only.
Bind colocated motion at 0x414, history at 0x418, histogram at 0x420,
picture scratch at 0x4b8 and status at 0x424. They use read-write
mappings. The colocated and history backings are 20 KiB and 12 KiB.
The setup gives 37 history units of 256 bytes and a 1 KiB scratch
extent. The decoded, forward and backward picture slots use the same
sector-stored pitch and plane split as the measured progressive MPEG-2
case. For MPEG-4 bind the current picture to the unused backward slot
on I and P pictures, as in the vendor trace. Preserve opaque temporal
state across pictures and stop reuse after ambiguous completion.
MPEG-4 shares the submission fencing, status validation, and immutable
surface backings of the MPEG-1/2 path. Reference backings cannot cross
codec boundaries.

The current offline parser covers rectangular, progressive, coded I/P/B
VOPs. Resynchronization, quantization mode, quarter-sample mode and
rounding are represented explicitly. Qualify their combinations with
appropriate fixtures before advertising the corresponding feature.
Sprite, field and data-partitioned streams need separate capture and VA
qualification. [NVIDIA firmware record](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h) · [Published Tegra MPEG-4 command draft](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328559.html)

### MPEG-4 Part 2 for VA clients

`TEGRA_EXPERIMENTAL_MPEG4` exposes Simple and Advanced Simple
with NV12 surfaces. It uses the existing VA surface generation
checks for the forward and backward anchors. Stock FFmpeg sends
one complete macroblock payload with the in-band video packets.
The buffer starts at the byte containing the first macroblock
bit and carries that bit's offset. FFmpeg sends layer and picture
metadata separately. [Stock FFmpeg MPEG-4 VA callback](https://ffmpeg.org/doxygen/trunk/vaapi__mpeg4_8c_source.html)

Reconstruct the VOP prefix and coded header from the picture and
slice fields, including the quantizer, rounding and motion codes.
VA supplies B-picture reference distances separately and omits
the absolute VOP time. Use a synthetic increment and choose
the time-base code size so the header ends at the original bit
offset. Preserve the macroblock bits and the original trailing
padding. The shared NVDEC path appends its measured end records.
When resynchronization is enabled, the packet markers and their
headers stay in-band. The firmware takes one picture submission
and parses the packet boundaries internally. The frontend rejects
data partitioning, sprites and partial VOP payloads.
Video-packet header extensions pass through in-band for the tested
progressive Simple and Advanced Simple fixtures. The firmware returns
the same pictures with the repeated timing and motion fields present.

Interlaced Advanced Simple uses a frame submission with the VOL
interlace flag, VOP field order and alternate scan. The decoder
keeps both fields in one woven reconstruction and VIC reads
one visible frame. An interlaced B-VOP establishes the frame
cadence from the first preceding-anchor distance. Normalize
both B-VOP reference distances from timestamp ticks to frame
intervals before the firmware applies field parity. Preserve
the interval across reference pictures and reset it when
geometry or time-increment resolution changes. Reject B timing
off that cadence before submission.

## Native 12-bit 4:2:0 readback

The fenced Xavier traces identify P012 as VIC format 99. Its planes
have 16-bit little-endian storage with the twelve coded bits in the
high bits of each word. Use the same byte pitches and block-linear
geometry as P010, with the P012 format selector in both VIC input
and output. Address and allocation lengths remain in bytes while
VIC plane widths count samples.

`TEGRA_EXPERIMENTAL_P012` exposes HEVC Main12 decode and adds
the 12-bit render-target format to the experimental VP9 Profile 2
configuration. Match the picture depth to the actual render
target and preserve P012 through VA image download. For HEVC Main12,
stock FFmpeg sends extended VA picture and slice records. Validate
the supported basic 4:2:0 subset before using their base fields.
Preserve the depth in the NVDEC picture record and reject unsupported
range-extension tools. P012 scaling and encoding remain outside
this measured readback path.

## VA image transfers on Xavier NX

For linear 4:2:0 uploads, each plane whose pitch equals its visible row size
can use one contiguous copy. Each plane retains its own mapping, offset and
pitch, including split PRIME layouts. Padded planes and downloads still copy
only visible rows. Reads from write-combined NvMap memory are sensitive to
copy size. A trial that also coalesced reads raised median 4K readback time
from 9.11 to 92.29 ms on the same board.

The [VA image microbenchmark](../tools/benchmark-va-image-transfer.c) uses a
reusable ordinary VA surface, a tight NV12 image and 16 calls per operation
after warm-up. Each round checks all output bytes. Four interleaved runs of
each driver on Xavier NX gave these median latencies in milliseconds.

| NV12 size | Pitch | Previous upload | Contiguous upload enabled | Previous readback | Final readback |
|---|---|---:|---:|---:|---:|
| 854×480 | Padded | 0.92 | 0.93 | 1.61 | 1.54 |
| 1280×720 | Tight | 1.68 | 1.37 | 2.06 | 1.84 |
| 1920×1080 | Padded | 3.71 | 3.60 | 3.35 | 3.23 |
| 3840×2160 | Tight | 13.11 | 11.96 | 8.24 | 7.85 |

Private linear NV12 VideoProc destinations without an encoder usage hint
prefer a cacheable NvMap allocation before VIC first writes their pixels.
DMA-BUF synchronization still brackets CPU access. This allocation preference
can fall back to write-combined NvMap or native GEM under allocation pressure.
Existing backings retain their original mapping policy. Images used only as
encoder inputs and split/imported surfaces follow their existing policies.
Tiled decoder frames still require detiling before ordinary CPU image access.

On Xavier NX, stock FFmpeg decoding AVC, resizing on VIC, downloading 1920×1080
NV12 and hashing every visible byte improved from 38.16 to 49.95 fps. FFmpeg
user and system time fell from 46.31 to 27.04 ms per frame (three paired
96-frame runs). Both versions used `vaGetImage` for the download and produced
identical hashes. The input decoded frames remained hardware-resident until
the VIC operation.

### Cropped Main10 input on Xavier NX

A private linear P010 surface can satisfy both the visible VA layout and the
encoder's CTU-aligned input layout. The two views use the same pitch and UV
offset. VIC keeps its qualified visible geometry and plane heights. Where the
encoded footprint needs more rows, the driver reserves a later UV start and
sufficient trailing storage without submitting a taller linear-to-linear blit.

A CPU upload fills the visible pixels and duplicates the last visible samples
directly from the VAImage during its original write. An encode of that surface
can send its backing straight to the existing tiler. A private linear VPP
output instead receives a single read/write CPU reservation to extend only
its invisible right and bottom edges. The visible interior remains in the
original GEM. The final tiling operation and fence checks still run. A later
write clears any previous upload's edge-valid flag. Imported and exported
surfaces keep their allocation and padding contracts, with a separate private
staging allocation when necessary. Native or split layouts use the existing
conversion path.

On Xavier NX, stock FFmpeg Main10 CQP controls produced identical encoded
bytes and software-decoded visible frames with both drivers. Each 12-frame
upload used 12 VIC tiling jobs and 12 NVENC jobs. The scale-then-encode case
added 12 VIC scale jobs. Results below are medians of three alternating
144-frame runs. CPU time combines FFmpeg user and system time across threads.

| Input | Previous fps | Prepared fps | Previous CPU ms/frame | Prepared CPU ms/frame |
|---|---:|---:|---:|---:|
| 854×478 P010 upload | 116.69 | 162.16 | 9.47 | 6.81 |
| 1920×1080 P010 upload | 33.46 | 48.91 | 32.72 | 22.04 |
| 854×478 upload, VIC scale to 640×360, then encode | 71.75 | 194.07 | 14.87 | 6.63 |

Split-PRIME cropped encode matched the previously qualified bitstream and
native reconstruction. Ten- and twelve-bit PRIME VPP retained visible pixels
and outside-plane canaries. Host tests compare both upload preparation and
in-place edge extension with the original two-buffer implementation.

Process-local ioctl tracing on four frames counted 68 to 52 DMA-BUF CPU
synchronization calls on upload and 76 to 68 after scaling. Since a CPU
reservation has a start and end call, this removes two and one CPU access
intervals per frame, respectively.

### Direct Main10 decode to encode with a display crop

Stock FFmpeg can allocate a decoder surface larger than the encoder context
for the same visible picture. A trace of the following two files showed:

| Visible frame | NVDEC surface | Encoder context |
|---|---|---|
| 854×478 | 864×480 | 856×480 |
| 1920×1080 | 1920×1088 | 1920×1080 |

In both cases `vaBeginPicture` rejects the oversized surface before the
first encode submission. The stock command negotiates no packed sequence
header carrying the visible crop. The VA HEVC sequence fields specify the
coded luma extent. In the 854×478 case, neither the surface nor the encoder
context contains the exact visible width. Relaxing the size guard alone
would give the driver insufficient information to write the correct output
crop or reconstruct edge samples.

For both verified **limited-range** streams,
`-vf scale_vaapi=w=iw:h=ih:format=p010le:out_range=limited` gave the
encoder a new VA surface of the visible dimensions. Explicitly preserving
the known input range causes stock FFmpeg to run VPP; the otherwise identical
identity scale was bypassed and reached the same rejection. Both outputs were
byte-identical to the HEVC generated by an explicit CPU download and upload
of the visible image. The VPP route keeps the visible pixels on the device.
The driver still maps the few rows and columns needed for edge extension.
Choose the actual input range when applying this technique.

The [NvMap CPU read benchmark](../tools/benchmark-nvmap-read.c) isolates the
readback behavior without a VA context, a DRM channel or a submitted engine
job. It uses equal byte counts and dynamically resolved libc `memcpy` for
write-combined NvMap, cacheable NvMap and ordinary heap sources. On this host
glibc 2.44 resolves `memcpy` to `__GI_memcpy` at offset `0xab700`; both
row and plane lengths use its same 64-byte NEON loop. An offset sweep found
that 4,096-byte calls can remain fast even when every call crosses a page.

CPU placement strongly affected the long write-combined reads. With
`--cpu-tour`, one process kept its two mappings and moved between CPU pairs.
After three measurements at each visit, the last whole-plane read of
8,294,400 bytes on CPUs 0/1 took 2.13–2.56 ms. On CPUs 2–5 it took
61.95–64.83 ms. Some first reads after migration to CPUs 0/1 were much
slower. The cacheable NvMap and heap whole-plane medians were 1.12–1.24 ms
on every CPU. Each CPU reports the same Carmel part and revision. The first
pair is in a different CPU cluster from the other pairs. These controls
identify a cluster-dependent CPU read cost on this board; the underlying
microarchitectural or firmware mechanism remains unknown.

Pool reuse and direct mapping have different ownership requirements. A mapped
VAImage can outlive a transfer, a surface can be overwritten or destroyed, and
PRIME clients can hold exported aliases. Reusing a previous upload based only
on a buffer address can return stale pixels. A direct mapped-image path needs
to carry the backing, CPU access reservation, layout and any dirty state from
map through unmap, including when an original public ID has been destroyed.
For queued encode handoffs, the current per-session input and status scratch
can be overwritten only after their previous firmware job retires. Pipelining
would require separate in-flight scratch and ordered status/error retirement
before publishing reference pictures or recycling coded buffers. The current
image-copy fast path preserves these lifetimes.

## H.264 encoder upload at 4K

The 4:2:0 encoder's 4K picture setup uses the existing macroblock,
pitch, packet, history and motion-buffer formulas. Cropped UHD
uploads use a pitch-linear NV12 surface at the complete macroblock
extent. For a progressive AVC decoder surface with matching coded
dimensions, VIC detiles directly into that buffer. The CPU fills
only the right and bottom margins with limited-range black. Other
inputs copy their visible pixels into an initialized staging buffer.
VIC uploads the complete extent, and the SPS signals the visible crop.
The lossless 4:4:4 configuration uses the same 3840×2160
geometry limit as the ordinary AVC encoder.

Private NV24 and P410 VA image uploads use CTU-aligned plane storage
at supported encode dimensions. Upload fills the coded margins from
the last visible sample and row while the CPU owns the buffer.
AVC and HEVC can tile the prepared image directly. AVC keeps its
macroblock geometry and addresses UV at the stored plane offset.
Image reads and VPP still use the visible dimensions.

## H.264 Constrained Baseline encoding

The H.264 encoder shares one 8-bit 4:2:0 I/P picture path across
Constrained Baseline, Main, and High. Choose the entropy mode from
the profile. Constrained Baseline writes profile 66, sets constraint
set 1, uses CAVLC and disables the High 8×8 transform. Main and High
keep their CABAC controls. The CAVLC firmware profile follows the
five-word difference measured against vendor Main for both I and
P pictures, including the two entropy-dependent quantization
control words. Validate packed SPS constraints and PPS entropy
before handing off any frame.

Constrained High shares the progressive High command and CABAC
I/P path. Its SPS sets constraints 4 and 5, while the profile ID
and PPS stay the same. The vendor's matched High and Constrained
High captures use identical firmware setup. VA clients use the
ordinary High profile with a packed Constrained High SPS. The
packed-header checks preserve those flags and reject incompatible
slice syntax.

## H.264 rate control

For H.264 I/P, NVENC mode 17 performs VBR and mode 18 performs
CBR at macroblock-row granularity. Keep target rate, peak rate,
VBV size, frame rate and intra period as session parameters. The
firmware picture record carries frame rate in Q8, bitrate and
buffer size in bits, and the normalized per-picture rates in Q8
bits per coded pixel. CBR uses the target as its peak and zero
for the separate VBR average field. This path uses the documented
NAL buffer selector and bounds the VBV value to the firmware's
signed 28.4 fullness field.

Allocate a private writable rate-control process buffer with
the encoder workspace. Initialize it once before the first
submission with the trace-confirmed fullness and complexity
seeds. The encoder mutex serializes access, and its fence protects
the firmware-updated state between jobs. An ordinary GOP boundary
does not reinitialize it. Changes to rate-control parameters or an
explicit reset reseed the process buffer at the next picture, without
changing the lifetime of prediction references.

VA configs select CQP, CBR or VBR for the progressive 4:2:0 H.264
profiles. The frontend snapshots the rate, VBV fullness and size,
frame rate, and QP limits for each accepted picture. VBR derives its
target from the declared peak and the VA target percentage. For
client-packed SPS, validate the single NAL HRD entry against the
configured bitrate and buffer size within the header's quantization
units. Preserve packed buffering-period and picture-timing SEI in
the corresponding access unit. If supplied, write the packed access
unit delimiter before the parameter sets. [NVIDIA NVENC rate-control ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvenc_drv.h)

## Cacheable CPU readback

VIC writes semiplanar downloads into the display's shared readback
staging buffer. The driver prefers a cacheable NvMap IOVMM allocation
for that staging buffer and uses the normal GEM allocation path if
the cacheable allocation cannot be imported. The readback mutex
covers buffer growth, VIC completion and the CPU copy. The exported
DMA-buf remains associated with the mapping. Begin-CPU-access
invalidates the cache after the VIC fence, and end-CPU-access releases
the CPU mapping reservation with the existing failure handling.
The staging allocation is reused across images whose extents fit it.

## HEVC decode geometry through 8K

The Main, Main10 and Main12 4:2:0 paths accept a coded extent through
7680×4352. The 4:4:4 paths accept through 3840×2176 coded at each depth.
HEVC slice data and the assembled access unit share a software limit of
16 MiB less the 4 KiB NVDEC read padding. The stream buffer grows on demand.
The 4:4:4 reconstruction uses a full-height UV plane with
twice the luma byte pitch and the UHD filter scratch layout.
NV12, P010 and P012 VA surfaces, image readbacks and VPP inputs
accept the larger extent. For VPP, validate the source against the
storage limit for its format and the target against the 4096×4096
output limit. The source rectangle can crop the coded padding before
VIC scales directly into the output surface.
VIC can scale, rotate or mirror NV24 or P410 and convert it to
NV12 in one job. The decoder-backed path reads the tiled 4:4:4
planes directly, and the upload path reads their pitch-linear
equivalents. Source UV pitch is expressed in pairs of samples at
full luma height. Rotations and mirrors use the vertical chroma
centering observed in the NVIDIA transform trace. An explicit
SDR request can convert range and BT.601 or BT.709 matrix in the
same job. The 4:4:4 selectors and NV21 lane arrangement carry Cb
before Cr in the matrix, and P410 full-range input uses all 1024
sample levels. P010 and P012 can also scale and convert SDR
range and matrix to NV12 in one job. Their selectors use the
same Cb-first matrix order and feed the VIC's internal 10-bit
matrix domain.
For scratch sizing, round each coded dimension up to 64. The
motion slots and the first three filter regions use the full
aligned dimensions. When that area exceeds 2,228,224 luma
samples, the two remaining regions use one quarter of the
aligned height. In that layout the filter-above region consumes
`11*W + 352` bytes per scratch row, while the SAO-above region
consumes `3*W`. On the smaller layout the full aligned height
applies and the filter-above overhead is 176 bytes per row.
Both layouts preserve the writeback and fence checks.

The HEVC decode setup carries the PPS disable-deblocking flag
and the reference-list syntax flag for Main and Main10. The
picture-level Cb and Cr quantizer offsets use separate signed
bytes with a range of −12 to +12. For
each independent slice, compare the client reference lists with
the short-term order derived from the RPS and apply any list
modification indices read from the slice header. The firmware
receives the default lists in its setup and uses the original
slice data to apply modifications independently for each slice.
The NVENC-produced streams exercise the AMP, transform-skip,
CABAC-init, and PPS fields together. The PPS flags for weighted P
and B prediction occupy bits 1 and 2 of the setup word at
`0x6c`. NVDEC reads the weighting tables from the submitted
slice data.

## HEVC decode minimum extent

The VA decode minimum is a 136×104 coded picture for all six
HEVC profiles. The same limits apply when querying attributes,
creating contexts and validating coded picture parameters.
Surface storage can describe smaller visible dimensions where the
HEVC conformance window crops a supported coded surface. The
existing tiled pitch and 64-aligned scratch calculations cover
the lower bound. The boundary comes from Xavier vendor tests and
independent decode of all six advertised profiles.

## HEVC decode scaling lists

Each VA picture with scaling lists enabled requires one
`VAIQMatrixBufferHEVC` with the effective matrices, including
the inferred defaults when applicable. The VA frontend copies
the DC coefficients and transposes the raster matrices for
NVDEC's column order. The worker writes a 1,008-byte payload
under the session lock before setting bit 6 of the SPS word at
`0x60` and submitting the existing `0x580` relocation. The next
picture reuses the allocation and supplies its own matrix when
the feature is enabled. When it is disabled, the flag tells
firmware to bypass the table.
[libva inverse quantization matrices](https://intel.github.io/libva/structVAIQMatrixBufferHEVC.html) · [Tegra scaling-list buffer layout](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328553.html)

## HEVC Range Extensions picture controls

Keep the VA Range Extensions parameters with the active
picture. The SPS word at `0xdc` carries transform-skip
rotation and context, implicit and explicit residual DPCM,
intra smoothing disable, high-precision offsets and persistent
Rice adaptation. The PPS word at `0xe0` carries the actual
log-two transform-skip block size and cross-component
prediction. NVDEC consumes the coded slice data. The supported
controls do not require rewriting slice syntax. Extended
precision processing, CABAC bypass alignment, scaled SAO
and CU chroma QP adjustment are separate acceptance items.
[libva HEVC Range Extensions parameters](https://github.com/intel/libva/blob/master/va/va_dec_hevc.h) · [Tegra NVDEC Range Extensions setup layout](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328553.html)

## HEVC decode filter and PCM controls

Carry the PPS filter defaults in NVDEC's picture setup. The
hardware expects signed beta and tC bytes at offsets `0x6a`
and `0x6b`, twice the coded divided-by-two values. The PPS
control and override bits enable the firmware to read the
corresponding slice flags and offsets from the original slice
headers. The slice chroma QP flag in the same word indicates
whether the firmware should read chroma offsets before it
reaches the filter syntax.

For PCM, program the enable bit, actual sample bit depths,
minimum and maximum log-two block sizes, and PCM filter disable
bit in the SPS word at `0x60`. The VA picture supplies these
fields even when individual coding units in the slice are
encoded with the usual transform syntax.
[NVIDIA NVDEC picture layout](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h)

## HEVC encode geometry at 4K

For Main and Main10, keep the visible width and height separate from
the CTB-aligned extent. A 3840×2160 source encodes as 3840×2176 and
signals a bottom conformance crop of eight chroma units. The existing
surface pitch, history and bitstream capacity formulas match the 4K
NVIDIA reference. Main10 retains its separate reconstruction chroma
pitch and allocation. VA advertises the coded height separately from
the maximum visible height and checks the source extent when it
queues each picture.

For a pitch-linear Main or Main10 source that needs padding, VIC
copies the visible rectangle into the coded staging surface. The
target and slot rectangles match the source crop, so VIC does not
scale the pixels. The CPU then extends the last luma sample and
chroma pair to the right and repeats the last row of each plane
at the bottom. This keeps the existing padding bytes without a
CPU read of the entire input. The full coded surface then goes
through the normal VIC block-linear upload.

The encoder retains two prediction slots and up to three displaced
reconstruction pairs. A pair can return to a prediction slot only
after its published surface has expired and neither plane is
poisoned. A client retaining a surface keeps its GEMs alive even if
the encoder evicts the pair from the cache. The submit path removes
a reusable pair from the cache before preparing the picture and
publishes the new reconstruction only after successful completion.

## HEVC rate control

Xavier uses RC modes 17 and 18 for HEVC 4:2:0 Main and Main10. The
picture setup uses Q8 bits per coded luma pixel per picture for the
target and peak. Normalize by the 32×32 CTB-padded extent and the
configured frame rate. CBR leaves the target field zero and sets
the peak to the requested bitrate. NAL and VCL CPB limits are both
supplied in bits. Initial fullness defaults to one tenth of the CPB
and is stored in Q4 bits in each of the two fullness fields.

The writable state belongs to the encoder instance and survives
ordinary IDRs. Each VA job carries a snapshot of the effective
rate settings. The worker reseeds the process buffer before a
submission if the settings changed or the client set the VA reset
flag. Initialization seeds the measured HEVC complexity history,
the GOP period and prior QP. For VBR, initialize Bavg at the
published ABI's zero center. The vendor library used a positive seed
in the captures. With a zero seed, the same four-GOP clips landed
closer to the requested bitrate. On each IDR the SPS VUI carries the
configured frame-rate ratio. The VA path preserves the client's
rational rate, while firmware receives its Q8 approximation. The
native probe derives the ratio from the Q8 rate. NVIDIA's captured
CBR and VBR streams signaled the frame rate in the VUI and omitted
HRD parameters. The driver follows that signaling policy. See the
[HEVC VUI syntax](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.265-201304-S%21%21PDF-E&lang=e&type=items#page=294).

## Native GEM diagnostics

The DRM observer snapshots an exported DMA-BUF through an observer-owned
read-only mapping between DMA-BUF CPU synchronization calls. If
`process_vm_readv` cannot read the mapping, it copies through a private
nonblocking pipe in chunks bounded by `PIPE_BUF`. Either path must copy the
entire requested range and complete the CPU synchronization before publishing
bytes.

For selected writable bindings, the observer holds a DMA-BUF reference and
tracks byte intervals by backing device and inode. It publishes post-submit
bytes only after a confirmed wait and suppresses captures affected by known
overlapping submissions. Uncertain completion or untrackable writes suppress
further payload capture in that process. Use controlled trace processes with
stable DRM descriptors. The interval tracker covers selected bindings, and
descriptor reuse concurrent with observer bookkeeping remains outside this
validation. Use separate runs with capture disabled for timing acceptance.

## Implementation order

1. Record the MMAPI traces and map public ABI declarations to observed values. Inventory the local kernel, engine classes and firmware. Establish a minimal direct job on both codec engines using generated inputs.
2. Implement the DRM transport and typed object/lifetime model with hardware-free tests and an injectable ioctl boundary. Implement fence, timeout and teardown behavior before adding pipe depth.
3. Add VA display and surface lifecycles, download/upload, and one VIC operation. Prove data layout and synchronization independently with known patterns.
4. Add direct NVDEC H.264 and direct NVENC H.264 to the VA frontend, then validate a connected decode, scale and encode graph. Use a single-context oracle first and test concurrency before adding profiles.
5. Build out the codec/profile matrix with differential checks. For each failed case, record the first divergence and source of the limitation. Add additional layouts or codec translation when evidence supports them.
6. Run Go-VOD integration and mixed workload tests, report coverage and blockers, and iterate until every acceptance row has evidence.

### HEVC 4:4:4 encoder surface evidence

The NVIDIA SDK encoded eight progressive pictures each from NV24 and
P410 at 320×240 and 854×480 on Xavier. Native FFmpeg decoded them as
HEVC Range Extensions and reported `yuv444p` and `yuv444p10le`,
respectively. Both sizes displayed the requested dimensions. Lower
chroma bits were populated in the P410 source and decoded pictures
at 320×240.

Matched NV12 and P010 traces isolate the chroma-mode configuration.
In every 320×240 picture, NV24 and P410 encoder configs differed
only at 0x68, where P410 sets bit 6. Relative to 4:2:0, the
chroma-format field in 0x64 changes from 1 to 3 and the surface
words at 0x20, 0x40, and 0x60 change from 0x002 to 0x302.
VIC used format 62 for NV24 and 76 for P410. Its output geometry
encoded full-height chroma and counted chroma pairs. The encoder
bound both source chroma methods to the same interleaved plane.

| Visible size | Coded size | Encoder luma pitch field | Source UV pitch field | Reference and reconstruction UV pitch fields |
|---|---|---:|---:|---:|
| 320×240 | 320×256 | 320 | 640 | 640 |
| 854×480 | 864×480 | 896 | 1728 | 1792 |
| 3840×2160 | 3840×2176 | 3840 | 7680 | 7680 |

These are firmware pitch fields. Buffer extents count bytes. For
example, at 854×480 the observed NV24 chroma allocation was 917504
bytes and the P410 allocation was 1835008 bytes. Keep separate
source and reconstruction pitch contracts and size the mappings
from their byte layouts. HEVC conformance-window offsets use a
one-luma-sample unit in both dimensions for 4:4:4.

Raw captures and independent frame hashes are under
`state/vaapi-tegra-review/nvenc-hevc-444-20261206T040250Z` and
`state/vaapi-tegra-review/nvenc-hevc-444-cropped-20261206T040438Z`
in the host's recognize-backend checkout. The SDK runs qualify the
reference input and hardware configuration. The direct and VA paths
require separate qualification.

### AVC lossless 4:4:4 encoder evidence

The Xavier SDK accepted NV24 and encoded eight pictures at 320×240
and 854×480, split evenly across engine classes 0x21 and 0x22.
Independent software decode matched every source sample. The
captured setup selects chroma IDC 3 and transform bypass in word
0x64, clears the CABAC bit and rate-control QPs, and retains the
ordinary 0x002 block-layout word. All three AVC surface descriptors
use a chroma byte pitch equal to twice the macroblock-aligned
width. For 854×480 that is 1728 bytes, with an 896-byte luma pitch.
The submit binds the interleaved UV plane at both source methods,
as in AVC 4:2:0.

The initial direct encoder qualification used engine class 0x21. It writes High 4:4:4
Predictive SPS/PPS with transform bypass and CAVLC at QP zero.
Its I/P stream leaves constraint set 3 clear. The SDK trace sets
that intra-only constraint even though the SDK emits P slices.
One-sample conformance crop units retain the exact visible 4:4:4
dimensions. Both direct reconstructions and software-decoded
streams matched their NV24 input at both tested sizes.

Reference inputs, raw firmware captures, slice-header logs and
hashes are stored under
`state/vaapi-tegra-review/nvenc-avc-444-lossless-20261206T042131Z`
in the host's recognize-backend checkout.

### VP9 Profile 0 encode packet and buffer evidence

Xavier's SDK encodes NV12 through NVENC application 4. Eight-picture
runs at 320×240 and 854×480 use single-tile, error-resilient Profile 0.
The visible sizes remain 320×240 and 854×480 while the firmware surface
descriptors cover 320×256 and 896×512. The usual NVENC luma and
interleaved chroma methods bind source and reconstruction planes.
Inter frames add the preceding reconstruction at 0x500 and 0x518
and ping-pong buffers through 0x52c and 0x530. Map identities, extents,
and before/after snapshots are recorded per submission.

The firmware bitstream buffer at 0x71c begins with four zero bytes
followed by tile data. The status record at 0x718 reports tile length
in bytes at offset 0x08. The SDK prefixes the uncompressed and
arithmetic-coded headers. It appends one zero byte when the tile
ends with a byte in the reserved superframe-marker range. The
keyframe header writer reproduces the measured single-tile,
default-probability mode. Inter frames carry variable-length
compressed headers and still require independent header generation.

The SDK command-line requests for constant QP 24 and 80 produced
identical IVF streams with parsed quantizer indices that changed
across frames. Changing the requested bitrate from 4 Mb/s to
900 kb/s changed the inter-picture indices and payload. Rate control
for a direct encoder needs its own qualification.

All five traces, raw NV12 inputs, IVF packets, software frame hashes
and the machine-readable submission report are in
`state/vaapi-tegra-review/nvenc-vp9-buffers-20261206T043706Z` in
the host's recognize-backend checkout.
[NVIDIA V4L2 encoder formats](https://docs.nvidia.com/jetson/archives/r36.4.3/ApiReference/group__V4L2Enc.html)

The direct keyframe transport regenerates the 4096-byte setup and
the probability table for both measured sizes byte for byte. The
NVENC seed puts the active keyframe chroma and partition
probabilities in the inter slots as well as their normal slots.
Unused segment probabilities are set to 255 and unused compound
reference probabilities are zero. The direct probe submits each
keyframe with private GEM allocations and publishes the
reconstruction only after the channel fence and status validate.

Independent software decode matched the direct VIC reconstruction
byte for byte for both sizes. The complete 320×240 packet matched
the SDK packet. At 854×480 the direct packet was 20443 bytes and the
SDK packet was 16562 bytes. The direct reconstruction at 854×480
recorded 47.86 dB luma PSNR and at least 46.42 dB chroma PSNR
against the original. These results qualify the fixed first-picture
setup at base quantizer 80. They do not establish SDK packet parity
for cropped input or rate control for arbitrary sequences.

The first two captured inter-picture tables match the forward
decoder probability table in active fields, after copying active
inter chroma and partition models into the otherwise unused key
slots and normalizing segment and compound-reference fields. This
establishes the table layout for the first inter-frame implementation.

Direct inter coding uses the preceding reconstruction in slot zero
and refreshes every logical reference slot. The firmware motion
workspaces swap roles between pictures. The error-resilient stream
uses default probabilities with transform-size selection and no
per-picture probability updates. A keyframe starts a new workspace
and reference chain. The driver holds the preceding planes under a
backing reservation until the submit completes. A failed submission
retires that workspace, and an ambiguous fence poisons the shared
reference planes.

At 854×480 the firmware processes a partial block at the right edge.
Programming the unaligned visible width in the firmware prediction
field timed out. With the SDK's aligned value, small chroma errors
appeared near the right edge in reconstructed P-frames. Extending
visible luma and interleaved chroma samples into the hidden horizontal
padding of each completed reference eliminated the mismatch with
loop filtering enabled. The CPU update follows the sector order of
the two-GOB reconstruction backing and runs before the reference
is published. The direct gate matched native FFmpeg on all 16
pictures across both geometries and two four-picture GOPs per
geometry at the fixed base quantizer 80.
[NVIDIA XBAR sector mapping](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/4X/a/0/8/a0808d84bcb2524b5ee54ddea208b294887cd42e.pdf#page=245) · [Linux DRM Tegra sector layout](https://linux.googlesource.com/linux/kernel/git/torvalds/linux/+/refs/heads/master/include/uapi/drm/drm_fourcc.h)

### VA-API VP9 Profile 0 encode

The NVENC-backed entrypoint exposes NV12 CQP independently of the
experimental VP9 decode entries. Its VA context can use the visible
or 64-pixel-aligned geometry, and the coded buffer cap follows the
aligned NVENC extent. The submit validates 24 fps when supplied,
base quantizer 80, one preceding LAST picture, full reference-slot
refresh, and a single displayed tile. It uses the client's loop
filter level and the chip's error-resilient motion and probability
policy. Stock FFmpeg leaves that flag unset. The driver emits it
because allowing the decoder to use temporal motion context on a
longer P chain produced divergent reconstruction on the tested
motion fixture.

The display worker holds the reference surfaces across job
submission, publishes native luma and chroma after fence completion,
and keeps the reconstructed GEMs alive after the client destroys the
context. The acceptance client rejects a request for quantizer 79,
encodes two four-picture GOPs with each geometry, and reads the
reconstructions and coded data after context destruction. Stock
FFmpeg exercises the same encode entrypoint and its own buffer
negotiation. The independently decoded packets show the requested
visible dimensions and keyframe cadence.

### NVJPG baseline JPEG encode

The running Xavier kernel binds NVJPG to DRM Host1x class 0xc0,
version 0x19. The encoder uses application 2 and binds setup at
0x708, status at 0x70c, entropy output at 0x710, and linear Y and UV
at 0x714 and 0x718. The planar path binds V separately at 0x71c.
The direct encoder owns these buffers until the completion fence
and uses the reported entropy length and completed MCU rows to
validate the output.

The setup contains the visible extent, 16-aligned coded extent and
byte pitches. Four canonical Huffman tables begin at 0x034, 0x064,
0x464 and 0x494. Entries combine a 16-bit code and its bit length.
The quantizers at 0x894 are 16-bit rounded reciprocals of the JPEG
steps, stored column first. JPEG uses the same tables with the
standard zig-zag order in the DQT marker. The SDK writes SOI, DQT,
DHT, SOF0 and SOS in userspace, then appends the hardware scan and
EOI. The direct path uses the same baseline 4:2:0 stream syntax and
treats the input as full range.

All eight sets of generated setup and header bytes matched their
SDK captures at 320×240 and 854×480 at quality 50, 75, 90 and 100.
Independent software decode verified each direct output. The
quality-90 NV12 direct packets matched the SDK's planar CPU-input
packets at both sizes. The reference setup captures are in
`state/vaapi-tegra-review/nvjpg-encode-reference-20261206T050420Z`
under recognize-backend.
[NVIDIA NVJPG device binding](https://linux.googlesource.com/linux/kernel/git/torvalds/linux/+/ca58a3dde621067333f481547db4afc587d7708a/Documentation/devicetree/bindings/gpu/host1x/nvidia,tegra210-nvjpg.yaml) · [ITU-T T.81 JPEG specification](https://www.w3.org/Graphics/JPEG/itu-t81.pdf)

### VA-API baseline JPEG encode

The JPEG profile uses EncPicture on NVJPG and accepts NV12 full-range
input. The frontend validates baseline 8-bit, single-scan 4:2:0
picture parameters and the standard Huffman tables. It scales the
provided quantization matrices using the requested quality, then
programs the same values used in the DQT marker. Packed headers
are checked against the dimensions, component ordering, and tables
before submission, and valid application and comment markers are
retained. A packed header may omit DHT for abbreviated MJPEG using
the standard tables. The driver assembles a full header when the
client leaves packed headers disabled.

NVJPG consumes the source and produces coded data with no video
reference or reconstructed output surface. The display worker
retains the source and coded buffer until the fence completes.
The libva JPEG client reads the coded buffer after destroying
the context and produces the same quality-90 bytes as the SDK
at 320×240 and 854×480. Stock FFmpeg produces identical decoded
pictures with complete tables, omitted Huffman tables, and a
sequence whose first packet carries the Huffman tables and whose
remaining packets reuse them.

### NVJPG baseline JPEG and MJPEG decode

NVJPG class 0xc0 uses application 1 for JPEG decode. It reads the
setup at 0x708 and the entropy scan followed by EOI at 0x710.
The status block at 0x70c reports the consumed scan length without
EOI. The decoder writes pitch-linear Y, U and V at 0x714, 0x718 and
0x71c. The class-0xc0 trace confirms the channel ABI
and a fence for each captured picture. In the grayscale path only
the luma allocation is published.

The 4096-byte setup carries four DC and four AC slots with stride
0x134. The 16 code-length counts in each slot are little-endian
words, and its symbol list begins at 0x90. The component descriptors
begin at 0x9a0 and store the horizontal and vertical block factors,
quantizer, AC selector and DC selector. Quantization steps at 0x9c0
follow JPEG zig-zag order. Native planar output uses selector 3.
The output strides and allocated row counts cover the complete
MCU rows, with a bounded input allocation after EOI for engine
lookahead.

The generated setup matched the SDK's 320×240 captures byte for
byte for 4:2:0, horizontal 4:2:2, 4:4:4 and gray. Direct NVJPG
also decoded vertical 4:2:2 and a cropped 854×480 image with
restart markers. Independent native software decode agreed to
within one code value across all six fixtures. The sequence probe
retains quantization and Huffman tables after successful decode
and applies them to the next scan when they are omitted. The
same abbreviated frame is rejected when decoded on its own
without any quantization tables. The parser accepts canonical
sampling factors for these formats. An equivalent 4:2:2 ratio
using repeated chroma blocks inside each MCU timed out during
direct evaluation and is rejected before submission.

Reference traces and inputs are under
`state/vaapi-tegra-review/nvjpg-decode-reference-20261206T052219Z`
and the additional inputs are named `422v.jpg` and `restart.jpg`
under the directory named by `current-nvjpg-decode-extended`.
[NVJPG firmware definitions](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328553.html)

### VA-API JPEG decode

Prefer cacheable NvMap mappings for the native output planes
because the CPU reads them during format conversion or image
readback. Keep the normal NvMap and GEM fallbacks. Wait for
NVJPG completion before CPU access, and use DMA-BUF read
sync for the source planes and write sync for the conversion
target. Complete the target sync before publishing the converted
surface.


JPEG VLD and EncPicture share the same profile and are enabled
when the NVJPG channel opens. VLD accepts baseline single-scan
JPEG parameters and entropy data. The worker applies each valid
table update in submission order and keeps the resulting tables
only after the picture completes successfully. The entropy
buffer accepts input with or without EOI because VA clients may
submit just the scan. The packed hardware submission always
includes EOI.

Output is NV12 for 4:2:0 and native Y800, 422H, 422V, or 444P for
the other qualified sampling layouts. The original 4:2:0 frontend combined the two native chroma planes in a CPU copy. Native planar
surfaces retain their NVJPG-backed GEM allocations until release.
VA synchronizes image access through the existing surface and
worker synchronization.

Stock FFmpeg decoded all six direct fixtures with byte-exact
agreement after repacking the direct 4:2:0 reference as NV12.
Its mixed-header four-picture MJPEG stream remained within one
code value of independent software decode. The libva client
queues an image with tables and then a second image without
table buffers. Both complete on NVJPG and remain readable after
context destruction.

### JPEG hardware surface handoffs

On Xavier NX, NVJPG can decode baseline 4:2:0 straight into a private
pitch-linear NV12 GEM. Firmware memory mode zero writes interleaved chroma
at the UV offset and uses the luma byte pitch for both planes. Only the Y and
UV addresses are bound. The driver publishes this backing after fence and
firmware status validation. A consumer can read it back, pass it to VIC or
use it for hardware encoding. Native planar mode three preserves the
individual planes of other sampling formats. The FFmpeg Tegra submission
documents the native NV12 mode and its two-address binding.
[NVJPG setup definitions](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328553.html) · [Tegra MJPEG decoder](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-May/328561.html)

Private decode uses this layout when the visible height covers whole
16-row MCU groups. For shorter final groups, NVJPG needs storage through
the end of the MCU; the established VA layout can put UV immediately after
visible luma. The existing conversion then copies only visible pixels. PRIME,
split and native-modifier destinations retain their projection and padding
contracts. Gray, 4:2:2 and 4:4:4 retain native samples without a forced
conversion to 4:2:0.

For encode, NVJPG can bind the two offsets of a private linear NV12 allocation
directly when the visible extent covers whole 16×16 MCUs and its pitch matches
the encoder setup. The driver holds one backing reservation through job
retirement. An ambiguous submission or wait poisons a directly bound backing.
For partial MCUs, a private staging copy repeats the right and bottom samples.
Shared inputs likewise use staging to isolate externally held storage.

Stock FFmpeg on Xavier NX produced identical output hashes for decode and
identical MJPEG packets for encode, decode/encode and resize/encode. Three
paired 192-picture runs from a 320×240 source gave the following medians.
Decode includes CPU readback. The resize case includes one VIC resize to
640×480 per output frame.

| Operation | Previous fps | Native handoff fps | Previous CPU ms/frame | Native handoff CPU ms/frame |
|---|---:|---:|---:|---:|
| Decode | 186.77 | 423.84 | 6.51 | 3.79 |
| Encode | 200.84 | 476.43 | 6.00 | 3.08 |
| Decode and encode | 95.43 | 239.10 | 10.84 | 4.68 |
| Decode, resize and encode | 64.02 | 176.31 | 15.40 | 5.96 |

The 320×240 direct encode and the 854×480 staged encode matched the archived
NVIDIA SDK bitstreams byte for byte. Table reuse, 16×16 and 4096×4096
decode, the 4094×2174 partial-MCU fallback, and gray, horizontal/vertical
4:2:2 and 4:4:4 decode matched the previous qualified frame hashes.

### HEVC native 4:4:4 decode

Matched SDK traces at 320×240 show that the 4:4:4 input uses the
same scratch layout as 4:2:0, chroma format 3 and twice the
chroma pitch in the NVDEC setup. NVDEC reconstructs into native
NV24 or P410. The following vendor VIC job loads the full-height,
full-width interleaved chroma and converts it to a 4:2:0 display
surface. Direct readback preserves the native sampling and uses
the same measured block-linear layout.

The 4:4:4 fixtures use CTB32 and one SPS short-term reference
set. The tile descriptor uses the sequence CTB size. For an SPS-
selected set the slice carries the POC and selection flag, which
accounts for nine bits in the firmware skip field. The caller
provides the single decoded SPS reference set, and the decoder
matches its POC to a retained reconstruction before submission.

All 32 native NV24 and P410 pictures at 320×240 and cropped
854×480 matched FFmpeg byte for byte. Low bits beyond eight-bit
precision appeared in every P410 component in every frame.
Main and Main10 IDR regressions passed with the same backend.

The SDK decode traces are under
`state/vaapi-tegra-review/nvdec-hevc-444-reference` with a timestamp
in the recognize-backend checkout. The current-reference pointer
resolves the exact artifact directory.
[NVIDIA NVDEC picture ABI](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)

### VA-API HEVC Main 4:4:4 decode

The VA frontend exposes Main 4:4:4 at 8, 10 and 12 bits on
NVDEC.
The worker retains native NV24 and P410 GEM backing and uses
VIC for linear readback. VA exposes 444P for eight-bit surfaces
and Y410 for ten-bit surfaces. Download converts the layout
without spatial chroma resampling or reducing sample depth.

For 12-bit 4:4:4, prefer cacheable NvMap DMA-BUF reconstruction
backing. Image download maps the fenced surface and reads the
XBAR sectors into the caller's packed Y412 image. The luma and
interleaved chroma preserve their high 12 bits. This path avoids
an intermediate linear surface. The driver can also transfer
Y412 to and from driver-owned linear surfaces.

A PRIME2 export of Y412 waits for the source and packs an
independent linear DMA-BUF using the same image download code.
It accepts read-only export requests and returns one object,
one layer and one plane. Its pitch is eight bytes per pixel and
its dimensions are the VA surface extent. A conformance crop
can make the client's visible image smaller. The descriptor
owns the packed storage independently of the VA surface and
of the decoder's native references.

A linear Y412 PRIME2 import owns a reference to one DMA-BUF and
records its byte pitch and offset independently of the decoder's
native layout. Image transfers copy the packed rows directly.
NVDEC reconstructs into its own reference surface, and the queued
job packs the result into the imported rows before signaling surface
completion. Re-export returns the original object and layout.

For video processing, VIC selector 93 consumes the 12-bit
semi-planar P412 data directly from a native reconstruction or
a private uploaded surface. Imported Y412 is packed, so the
worker unpacks it to temporary semi-planar storage before
submitting the VIC job. The same geometry and scaling path
can produce NV12 or native P012. The P012 path retains matrix
and range and preserves the low sample bits in the reference
conversion.
[FFmpeg Y412 mapping](https://github.com/FFmpeg/FFmpeg/blob/master/libavutil/hwcontext_vaapi.c)

The short-term reference path parses unpredicted inline sets
directly. For SPS-selected or predicted inline sets, the
long-format VA client supplies the resolved decoded picture
buffer and current-reference flags. Order past pictures by
descending POC and future pictures by ascending POC. Match
active references to their retained reconstruction, allowing an
inactive picture to have no retained backing after random access.
The parser verifies the SPS selector or consumes the predicted
inline syntax up to the client-supplied RBSP bit count. It then
validates each independent slice's reference lists and carries
the complete bit span from POC through the RPS to the firmware.
[libva HEVC picture parameters](https://github.com/intel/libva/blob/master/va/va_dec_hevc.h)

Resolve slice-defined long-term references against the VA DPB
using POC LSB and, when signaled, the accumulated MSB cycle.
Append active long-term pictures to both initial lists after
the short-term pictures. Retain inactive long-term pictures
when they have a backing. The NVDEC mask uses bit 15 for slot
zero and decreases toward slot 15. A single selected SPS
long-term entry can be identified by excluding the explicit
entries from the client's resolved DPB. Multiple selected
SPS long-term entries need the table ordering and use flags
that the VA picture parameters omit.
[NVIDIA NVDEC picture layout](https://raw.githubusercontent.com/NVIDIA/open-gpu-doc/master/classes/video/nvdec_drv.h)

The 4:4:4 path programs the supported transform, CABAC,
deblocking and list controls from the VA picture parameters.

The SDK fixture generator leaves the Main 4:4:4 depth constraints
unset. The acceptance gate supplies those VPS and SPS metadata
bits so FFmpeg selects the matching VA profile. It preserves the
compressed slices and verifies all 32 VA output pictures against
the exact direct decode. The driver’s encoder now writes these
profile constraints itself. Its 320×240 eight-bit and ten-bit
encode/decode round trips each passed with one IDR, three P
pictures and all color samples matching native software decode.

## Synchronization audit across codec paths

The VA queue admits work asynchronously. Its per-display worker ordinarily
calls a synchronous engine operation. A Host1x syncpoint identifies the
producer's completion threshold in both cases below. A host wait parks
the calling worker until that threshold is reached. A queued
`DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT` lets Host1x hold the consumer while the
host can submit other work. Publication is a third decision: the driver
checks applicable firmware status, CPU synchronization results and surface
generations before returning success to the client.

| Boundary | Current implementation | Opportunity and dependency |
|---|---|---|
| NVDEC to VIC | Progressive single-view AVC can queue an eligible adjacent NV12 VPP job with an absolute wait on the exact NVDEC threshold. The driver still observes VIC completion and checks the producer status. Paired fields, MVC, projected or shared destinations, several transforms and encoder-target VPP follow the ordinary path. HEVC, MPEG-family and VC-1, VP8 and VP9 also use host completion before downstream processing. | Make the producer token and consumer eligibility common. Extend to private surfaces of supported layouts first. Withhold both outputs on producer failure, even if VIC already finished. Test reordering, fields, view pairs and reuse of surface IDs independently. |
| VIC to NVENC | Tiling, scaling and padding ordinarily complete on the worker before AVC, HEVC or VP9 encoding continues. Some paths also touch the pixels on the CPU between jobs. | Prefer accepting an already compatible native surface. For a remaining engine-to-engine edge, carry the VIC completion token into the encoder submit and retain the exact source, destination and mappings until retirement. CPU edge extension still requires access to completed pixels. |
| NVENC picture to picture | AVC, HEVC and VP9 wait on their submit threshold, read firmware status and coded output, and then update prediction state. VP9 bitrate control can use the completed packet size. | Independent sessions can use different physical engines. Pipelining dependent pictures also needs per-in-flight packet, status and scratch storage, reference-generation tracking, ordered commit and failure propagation. Preserve feedback dependencies for bitrate control. |
| NVJPG and VA image access | JPEG encode/decode waits before reading status or returning scan data or planes. VA upload, download, PRIME ownership transitions and coded-buffer mapping can involve CPU-visible data. | Keep CPU synchronization around actual CPU consumption. Avoid intermediate copies when the producer and consumer can share a compatible surface, with map lifetime and aliasing checked. |
| VA completion and teardown | Surface/coded-buffer waits, queue locks and object references coordinate software ownership. Engine completion and DMA-BUF CPU synchronization serve distinct contracts. | Retain these guarantees when moving a hardware dependency into a submit. A reached threshold alone has coexisted with an engine fault on Xavier. |

Use the same eligibility rules across codecs that share a surface layout and
submission ABI. Record exceptions with their concrete dependencies. For each
change compare CPU cycles per frame, throughput, first-output and tail latency,
jobs per engine per frame, and bytes copied. Validate exact output or matched
quality and bitrate across the affected profiles, plus concurrent cancellation,
failed producer publication, mapping lifetime and recovery.

The two-worker HEVC trace illustrates the difference. Each 48-frame vendor
worker issued 47 engine-side waits on the preceding encoded picture's exact
threshold. Each VA worker issued 144 successful host wait ioctls across
96 VIC and 48 NVENC jobs. This captures the tested path and observer.
It does not measure engine busy time or establish the throughput gain
from moving any single wait.

## Keeping pixels on the media engines

At each producer/consumer boundary, first check whether the consumer can bind
the producer's surface with the required crop, pitch, chroma order, bit depth,
and modifier. Next consider making the producer write a compatible private
surface or using a qualified VIC transform. If edge samples must be generated
on the CPU, keep the visible interior in place where its backing and ownership
permit that. A client requesting CPU pixels still receives them. Packet
headers, rate-control feedback and firmware completion status are separate from
pixel transfers and retain their synchronization requirements.

| Boundary | Pixel transfer to examine |
|---|---|
| NVDEC AVC, HEVC, MPEG-family/VC-1, VP8 and VP9 → VPP | Detiling into a GEM via VIC keeps pixel processing on-device. Prefer direct conversion from the tiled producer when its layout matches a qualified VIC input. |
| VPP → AVC/HEVC/VP9 encode | Prefer encoder-ready output. Check coded padding separately from visible geometry. Cropped UHD AVC, 4:4:4 edge extension and VP9 reconstructed-reference padding require their own sample and ownership rules. |
| NVJPG ↔ VPP/encode | Inspect native output chroma layout and NV12 input binding before interleaving or copying planes through the CPU. |
| PRIME imports and exports | Respect per-plane pitches, offsets, actual owner and padding. Gather into a required private allocation once. Avoid allocating another full-size CPU-mapped intermediate solely to change stride. |
| HDR → SDR and client image downloads | CPU tone mapping and a requested CPU download have explicit consumers. Replacing tone mapping requires equivalent transfer-function and gamut behavior. Preserve direct device paths for streams that do not require it. |

The cropped split-PRIME P010 → HEVC path now copies each visible source
row directly into the encoder's staging layout and replicates its edge
samples in the same pass. This retains the necessary private staging
allocation while eliminating the full visible-frame intermediate and
its second CPU copy. In `split-p010-fused-2pl9mq/`, four 854×478
pictures reproduced the archived encoded bitstream and all 4,898,544
reconstruction bytes. DMA-BUF synchronization calls across the worker
fell from 148 to 132. The 29 host sanitizer tests passed.
