# Vertex processing in the PS20 lab profile

The [combined shader trial](../../../firmware/agx/SHADER_TRIAL.md)
describes the guest and board captures required for a native result.
See [UMD_SM2_FAILURE_MODES.md](UMD_SM2_FAILURE_MODES.md) for the general
D3D9 SM 2.0 compiler and execution boundaries shared by the two stages.

| Failure | Check |
|---|---|
| HAL rejected before device creation | Windows 7 checks eight streams, at least twelve temporary registers and at least one static flow-control level for vs_2_0. Verify both D3D9 and 9Ex device results. |
| The regular package accidentally exposes the lab interface | Build both profiles. The normal driver retains the software vertex contract. |
| Invalid bytecode, partial position writes, unbalanced branches, invalid `defb` or invalid registers | Validate instruction count, token bounds, operands, `defb b0..b15` precedence, and both paths to oPos before publishing a shader. Reject unsupported operations and handle `NULL` runtime boolean tables safely. |
| Dangling handles and stale state blocks | Check shader ownership, invalidate references on deletion and release remaining objects at device teardown. |
| Wrong position or color after stream or state changes | Resolve declarations by semantic, check stream ranges, and use the same register snapshot for hardware and fallback. |
| Incorrect clipping, inverted Y or half-pixel drift | Use homogeneous clipping and D3D9 integer pixel centers. Compare the six raw vertex inputs, full mask and Windows readback. |
| Failed GPU submission drops or reorders work | Drain pending draws before CPU fallback. Apply the deferred vertex transformation exactly once on failure. |
| New DLL dependencies prevent loading on Windows 7 | Link with the Windows 7 kit and inspect imports in addition to the cold boot. |
