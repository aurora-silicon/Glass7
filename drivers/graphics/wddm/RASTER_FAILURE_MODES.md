# GDI raster operations

The kernel command buffer carries an array of rectangles and references to
VidMm allocations. The driver copies the fields needed for submission.
The command buffer and its pointers can expire before submission.

| Failure to avoid | Handling |
| --- | --- |
| Short commands or invalid subrectangles | Check the opcode-specific size, allocation indices, clip span and source and destination bounds before issuing the batch. |
| Wrong ROP3 input | BitBlt has no pattern and ColorFill has no source. Decline codes that depend on the missing operand or exceed eight bits. |
| Overlapping copies | Preserve the row and pixel order for copies within a rectangle. Plain SRCCOPY uses an overlapping move. |
| Wrong channel order or double application of alpha | Treat pixels as little-endian BGRA and use premultiplied source colors. Honor the source alpha flag and constant alpha separately. |
| Color-key mismatch | Compare RGB or all 32 bits according to the HonorAlpha flag. |
| Unimplemented scaling, mirroring or text operations | Decline unsupported opcodes and unequal source and destination sizes. |
| Kernel floating-point state corruption | Use bounded integer arithmetic and compile the kernel code without vector or floating-point registers. |

The boot receipt verifies local surface drawing. A trace showing RenderKm
submissions is needed to attribute any particular operation to this code.
