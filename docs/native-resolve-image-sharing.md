# Native resolve image sharing

`native_share_resolve_images` is an experimental, restart-only option, off by
default. At scale 1 the texture cache can lease a complete compatible resolve
image instead of recording a second image-to-image copy. Guest-memory resolve
writes and the resolver's present/fallback images remain in place. This does
not enable the incomplete `native_sample_resolved_images` debugging mode.

The first path accepts origin, complete-image, single-sample, exact-format
colour copies without exponent conversion. The destination must be a resident
single-layer 2D texture with no mips or replacement, exact dimensions, matching
placement/endian/pitch and a plain load representation. Signed/unsigned view
formats must be identical: resolve images were not created with the texture
cache's mutable-format list. Unsupported cases take the existing physical
copy. In particular many UNORM/SNORM pairs still copy; float formats with
identical signed/unsigned host representation can share.

`resolve_image_sharing.h` contains the API-free eligibility policy.
`texture_cache_resolve.cpp` handles cache attachment, fallback detachment,
views, layout tracking and counters. `resolved_image_lifetime.cpp` owns GPU
retirement: the last shared image lease schedules views/framebuffer/image/
memory destruction through the submitter. The submitter outlives both caches.
Cache-owned views are retired before the image lease they reference; retired
views retain a lease until the frame they were retired in has ended and the
submission current at its end has completed (the draws' descriptor sets of a
frame are found by view handle, so a view is never destroyed mid-frame, where a
new view could get its handle). BeginFrame collects them for every texture. Cache
eviction and ordinary loads release the alias and resume use of the cache's
original image. Layout is tracked on the shared image itself. Alias layout
changes are not hoisted across an open draws' render pass.

A complete write into a resolver image with an external lease goes to another
image (copy-on-write): the lease keeps its texels. A partial write goes into the
leased image in place, as without sharing, because a fresh image would hold only
the rectangle and the copy into the texture takes the whole image; the lease
then sees the newest texels, which the guest memory holds too. A bounded
spare pool keeps at most 16 idle/leased entries; only an unleased exact-size,
format/scale-compatible image may be taken for a complete overwrite. A recycled image
is not findable until its first new write succeeds (`serial != 0`), and its old
placement/index is removed. Pool reuse retains the image layout and uses normal
Vulkan barriers to order previous GPU readers; it adds no waits. The pool bounds
spares, not all snapshots temporarily retained by in-flight readers.
Idle entries may be displaced when the pool is full, so loading-time formats
cannot permanently block reuse in a later workload. Leased entries cannot be
returned for an overwrite. Leases and the pool are command-processor-thread
state; CPU writes enqueue invalidations rather than changing them directly.

Frame statistics report `resolve sharing a frame` and `resolve sharing guards
a frame`. Candidates equal shared + fallback. `live aliases` is a gauge; other
values are per-frame counts. `sampled` counts alias visits in the existing
binding tracking loop (signed/unsigned visits can repeat). Copy-on-write,
reuse and allocations expose pool behaviour. A warmed-up workload should be
checked for repeated allocations rather than assuming they are free.
Shutdown reports `Native resolve sharing shutdown: live aliases 0` after cache
texture destruction; submitter shutdown drains GPU retirement afterwards.

API-free tests tagged `[native_resolve_sharing]` cover eligibility and reuse
policy, including leases retained by old views. They do not prove GPU resource
integration or visual equivalence. First validate sharing coverage, layouts,
CPU invalidation, menu/scene changes and normal shutdown on the target GPU.
Then compare uninstrumented A/B/A runs with identical settings and binaries.
Fewer copies alone is not proof of a frame-time improvement. No title
addresses, shader hashes or title-specific presentation heuristics are used.
