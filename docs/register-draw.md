# Ordered register/draw producer contract

`rex/graphics/register_draw.h` and `register_draw_writer.h` provide a small,
title-independent bridge for host draw producers. The producer owns its game
layout, eligibility, ring reservation and guest-state commit. The SDK owns the
wire format, whole-payload validation and execution through existing handlers.

No title addresses, shader identities, device layouts, frame retention guesses
or per-game cvars belong in this API. A title may use the Writer to emit ordinary
PM4 without using the bridge, to measure producer and consumer changes separately.

## Wire format, version 1

All words in the guest stream are big-endian. Host Writer/Encode spans are in
host byte order. Custom type-3 opcode `0x67` is reserved for register/draw batches;
the outer packet must be unconditional. Its payload is:

1. Version (`1`).
2. Ordered consecutive type-0 register runs, with optional type-2 padding.
3. Exactly one final `DRAW_INDX`, with two words for auto-index or four for DMA.

The body is limited to 4096 words, plus one version word. Write-one-register
type-0 packets, out-of-range register runs, immediate-index draws, other type-3
opcodes and nested batches are rejected. A zero header is rejected: ordinary
PM4 treats zero as padding, so it cannot represent a single write to register 0.

These are normalized register indices/values and draw arguments, encoded with
existing PM4 field definitions. The payload contains no guest device pointers
or host pointers. An index-buffer DMA address still references ordinary guest
GPU memory and retains the standard backend's ownership/coherency rules.

`Encode` strips type-2 alignment padding and adds the wrapper. It can increase
small batches by two words; reserve the encoded size independently. Alignment
padding is relevant only when producing the original PM4 form, not inside a batch.

## Ordering and ownership

The producer checks `IGraphicsSystem::GetRegisterDrawProtocolVersion() == 1`
before emitting replacement batches. The common CommandProcessor implements
the contract for its backends; a custom graphics system defaults to unsupported.
Custom processors can opt out by returning zero.

The complete payload lives in the ordinary command stream, with that stream's
existing submission and completion lifetime. There is no global arena, worker
queue, host pointer, per-frame retirement rule or additional fence.

The consumer validates a copy of the reader before applying any register.
Then it routes runs through `ExecutePacketType0` and the final draw through
`ExecutePacketType3_DRAW_INDX`. Constant-block range updates, texture binding
dirtiness, backend state, VIZ, primitive/index setup, tracing, resolve behavior
and renderer draw counters remain in the central implementation.

Register writes execute even if the final draw's bin predicate fails. The final
draw uses its own predicate and VIZ token. The unconditional outer wrapper never
predicates the register runs. Waits, callbacks, queries, shader loads, resolves
and swaps remain ordinary packets outside this contract.

The disassembler classifies the batch as one draw and reports its register-write
actions. GPU traces record the owned payload and can replay it on processors
implementing this opcode; older SDK trace readers/plugins need updating.

## Producer transaction

1. Capture the title state at its actual flush/draw boundary, including inline
   writes and any resource/shader generations required by that title.
2. Build an owned plan without guest mutations. Writer uses caller-supplied
   bounded storage and reads big-endian source values into that storage.
3. Check all title-specific guards. Include command recording, query/fixup
   paths, uncommon state, implicit flushes, split draws and ring limits.
4. In verification mode, execute the original exactly once and compare packets
   and consumed guest state. Do not execute both draws into live targets.
5. In replacement mode, reserve the entire final size, copy payload words,
   commit only the represented guest dirty state and cursor, then let the
   normal ring submission publish it. No partial commit followed by fallback.
6. If any check fails before publication, call the original unchanged.

`Writer::Registers(mask, first, stride, source, alignment)` uses MSB-first group
bits. Each selected bit describes `stride` consecutive registers and the same
number of source words. It coalesces adjacent groups into one run. The game
supplies those arguments; the SDK never interprets the game's dirty masks.

Capability negotiation, inline ownership and deterministic validation mean a
valid published batch has no optional late backend eligibility check. A malformed
or unsupported batch is an explicit error (`rejected` + failed packet), not a
silent draw omission and not a late attempt to call the original producer.
Ordinary renderer draw failures still use the existing renderer's diagnostics.

## Statistics and testing

`QueryRegisterDrawStats(values, 3)` returns cumulative `consumed`, `completed`,
`rejected` counters. Completed means the CP processed the draw or skipped its
predicate, not that a GPU fence completed. Read these away from the per-draw
producer hot path. The counters may be sampled while work is still in flight.

Unit tests `[draw]` cover independent synthetic producers, all dirty-mask bits,
alignment, capacity/range bounds, malformed/truncated data and GPU trace decoding.
Each game additionally needs original-output verification and visual testing.

This changes virtual graphics interfaces. Rebuild and stage the executable,
runtime and all GPU plugins together; it is not binary-compatible with stale DLLs.
The experiment is opt-in at the producer. With no batches emitted, normal PM4
execution has no extra per-draw bookkeeping.

## Performance scope

This bridge can remove emulated producer overhead and outer packet dispatches.
It does not suppress register writes, shaders, draws, uploads or shared-memory
protection. Extra validation/copying can outweigh the dispatch savings. Compare
original, host-PM4 and bridge modes without detailed diagnostics before adoption.
Resource ownership/generation tracking is a separate extension with its own
upload and synchronization requirements.
