# Shader Model 2 execution boundaries

The PS20 build uses the Windows DDI size to bound translation. The
program belongs to the shader handle. Both the rasterizer and the
G15C specialization pass use its instructions. Keep the following
failure cases in the Windows qualification workload.

| Failure | Required behavior |
| --- | --- |
| Wrong version, missing END, trailing words, short operand list, oversized comment or instruction count | Stop at creation. Bound both the word cursor and the emitted instructions. Skip comments without interpreting their payload. |
| Out-of-range register, malformed modifier, undeclared sampler, duplicate declaration, matrix crossing a bank boundary | Check before narrowing indices, shifting masks, copying constants or indexing the execution buffers. Reject unsupported programs. |
| Stale constants on rebind, local DEF or DEFB shadowed by device state | Keep definitions in the compiled program. Resolve device constants and booleans at draw time. Exercise both branch outcomes and both rebinding draws. |
| Swizzle aliases the destination, partial output masks clobber another lane | Capture every source before writing the destination. Retain unwritten lanes. Compare the four readback locations in each translated draw. |
| Missing texture derivatives, wrong coordinate register, bad signed normalization, a discarded or depth-writing pixel still updates color | Use the two- and eight-texture draws, minification and magnification controls, packed vertex draw and depth/stencil sequence described in [MULTITEXTURE.md](MULTITEXTURE.md). |
| Unsupported operation mistaken for an affine specialization | Reject it from native submission. Preserve the compiled shader for software execution. Verify host input, sequence and mask independently of the Windows result. |
| Stale shader handle after deletion, an unbounded stack frame or a CRT dependency | Use the device's shader lists and existing deletion paths. Allocate the bounded program inside the heap-owned handle. Build and cold boot the freestanding DLL. |

The accepted subset has a 16,384-word input limit, 256 instructions,
12 temporaries, up to 32 local float definitions, 256 VS and 32 PS
constant registers. It supports 2D sampling, arithmetic, matrix
operations, and single-level static boolean branching in the VS.
Dynamic loops and relative addressing are outside this profile.
The UMD executes these operations in software except for draws accepted
by the [native specializer](TRANSLATION.md). No shader contains an
executable pointer or a guest-supplied GPU address.
