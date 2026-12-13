---
name: cpp-memory-management
description: Audit and implement Flova C++ memory ownership, phase allocation, failure recovery and resource budgets across embedded and Linux targets.
---

# C++ memory and endurance

Start with the board composition and compile flags. Use `packages/TRANSPORT.md`
for lifetimes. For each buffer identify owner, capacity, alignment, construction,
final borrower, release on failure/cancellation and overlapping phases. Include
third-party TLS, worker stacks and allocator metadata.

- Keep frequently accessed values resident and bounded. No Flova allocation in
  steady-state sampling, dispatch, encoding or polling. Never spill into flash.
- Prefer existing checked phase storage for transient objects. Do not retain
  session buffers through TLS admission or OTA to hide churn.
- Share space only with disjoint lifetimes. Account for partial writes,
  buffered frames, deferred callbacks and reentry. Prove alignment, C++11
  object lifetime and release ordering before reusing storage.
- Merging allocations increases the largest block needed. Use a pool only for
  measured pressure with fixed capacity, ownership and tested exhaustion.
- Never destroy an active worker's data on timeout. Bound jobs, separate
  cancellation from completion and publish results before reuse.

Compare identical profiles before/after. Report image, static DRAM, stack,
phase allocations and physical peak separately. A smaller type is not proof
of less fragmentation. Verify target layouts with the stock-DRAM gate. Fail
each new allocation independently, check cleanup and retry, and prove steady
state allocation counts stay flat. Compare low-water marks and largest blocks
at matching phases on hardware before claiming stability.
