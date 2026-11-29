# Resident code and interpreter rejoining

The interpreter must use the runtime ownership order already used by indirect
SPU dispatch: bounded resident code, task, overlay, primary image. A bounded
resident-code interval is authoritative even if no lifted function exists at the
requested address. Such a miss must continue interpreting live local-store
bytes rather than execute a stale primary-image lift at the same address.
Task and unbounded-overlay lookup misses retain their existing fallback order.

`spu_lifted_lookup` now owns this shared lookup, and indirect dispatch delegates
to it after its existing task identity selection. This change does not register
images, infer ownership from bytes, alter loads or invalidation, change image
identities, or enable any title-specific lift. NULL contexts retain wildcard
lookup compatibility. Region end is exclusive, using subtraction after checking
the lower bound to avoid addition overflow.

This is a resolver correctness regression; runtime benefit requires separately
validated module registration and routing evidence.
