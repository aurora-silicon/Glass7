# Failure model for the RAM-only draw queue

* Old guests, old firmware, generic VGA and a failed preflight must not
  accept requests through the new protocol. Use a new ID. Preserve CPU
  rendering for unsupported devices and primitives.
* Never trust a guest count, color, packed coordinate, fence or readback
  index. A malformed or repeated doorbell must not advance the producer.
  No guest pointers, GPU addresses or executable bytes cross this boundary.
* Keep slots occupied until the matching fence has retired and its result
  has been consumed. Back pressure, a lost caller, wraparound, stale or
  cross-process reads, and a timeout must not enable premature reuse.
* Preserve primitive order across batches, scissor edges, CPU fallback and
  errors during vertex fetch. Combine only opaque, equal-color draws that
  require no texture, depth, stencil, blending or destination reads.
* A partial or failed GPU submission poisons the queue. Drain or fall back
  before releasing the render target. Do not hold the CSM lock while the
  GPU executes or recycle addresses after a timeout.
* Retain independent Windows readback, full coverage checks on both sides
  of the transport, actual backend retirements and power checks. Verify
  legacy evidence separately. An emulated GPU pass cannot qualify firmware.
