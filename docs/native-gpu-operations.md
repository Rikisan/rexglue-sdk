# Native GPU operation diagnostics

`native_gpu_time_by_operation=true` profiles EDRAM transfers and logical
resolves by their source, destination, formats, samples, rectangle and variant.
It is off by default and implies GPU timing by kind. Use `frame_stats_interval`
and optionally `native_gpu_time_by_pass`; this is diagnostic instrumentation,
not an uninstrumented performance comparison.

`gpu_operations` owns the bounded table and formatting; `gpu_operation_scope`
connects it to the submitter. Existing timestamps carry an operation id.
Nested scopes restore their parent, so a transfer within a resolve is charged
to the transfer rather than counted again in the resolve. Draw-pass timing
remains separate. No submission boundaries, GPU waits, copies or shader
decisions are added or removed. With the option off, keys are not constructed
and no operation-table entries or timestamps are recorded.

Every reporting window contains JSON lines prefixed `Native GPU operations:`
(totals) and `Native GPU operation:` (the 24 most expensive groups). Totals
include all groups, their time by kind and `unlisted_gpu_ms`. Groups have
stable ids for this process. The table admits 1024 keys; further keys share
an overflow entry. Any nonzero `overflow_rows` or dropped GPU timestamp marks
makes detailed attribution incomplete and must be reported, not hidden.

Source/destination fields include guest format, Vulkan host format, samples
(the actual count), scale in quarters, allocation dimensions and base/pitch.
For transfers, base is EDRAM tiles, pitch is guest pixels, and `rect` is the
bounds of the requested guest rectangles clamped to the destination surface.
`host_pixels` sums the actual clamped/scaled scissors once per operation;
overlaps count again, and sample/stencil repetitions are not multiplied into
this number. `issued_draws` counts CPU-recorded transfer draws, including
conditional stencil draws the GPU may skip. Bounds and allocation dimensions
are not a proof of the number of shader invocations.

For resolves, destination base is guest bytes and destination pitch/width/
height are the guest copy descriptor. Host format and scale are zero (not
inferred); host pixels are not estimated because the paths differ. The key's
rectangle is the guest resolve rectangle. Time by kind distinguishes dump,
memory, image, texture and layout work inside the logical resolve. Not all GPU
work belongs to these scopes; compare attributed kind totals with the normal
GPU kind totals and retain the remainder.

Transfer variant bits: EDRAM parts in low bits; sample shading, stencil export
and stencil sample-mask selection in bits 8, 9 and 10. Resolve variants: copy
command in the low byte, sample selection in the next, signed exponent bias
stored as a byte at bit 16. Conditional-mask availability and actual GPU
execution counts are not inferred from these flags.

Calls count logical scope entries, including resolves whose individual paths
may reject the copy. Rectangle/draw counts describe recorded work; GPU time
describes completed submissions.
These can fall into adjacent reporting windows, as in the draw-pass table.
Capture a stable workload over several complete windows. The operation sum
is a subset of total GPU duration, not a second amount to add to it. CPU
readback wait also overlaps this GPU work.

The API-free table has unit tests tagged `[native_gpu_operations]` in
`unit_tests` when `REXGLUE_BUILD_TESTS` is enabled. GPU integration still
requires a user build and runtime capture on the target device. The SDK
contains no title layouts, callsites, shader names or semantic stage guesses.
