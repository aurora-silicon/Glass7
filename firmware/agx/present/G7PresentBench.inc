// SPDX-License-Identifier: MIT
// Mark each nonempty request at the USB -> COM1 boundary. The receive
// buffer can split a line anywhere. Never retain the contents in UART.
STATIC VOID G7PresentBench (UINT64 Bytes, UINT32 Count) {
  STATIC UINT32 Length;
  STATIC UINT32 Crc = ~0u;
  if (Count > 8u) {
    Count = 8u;
  }
  for (UINT32 I = 0; I < Count; ++I, Bytes >>= 8) {
    if ((UINT8)Bytes != '\n') {
      if (Length < 256) {
        Length++;
        Crc ^= (UINT8)Bytes;
        for (UINT32 Bit = 0; Bit < 8; Bit++)
          Crc = (Crc >> 1) ^ (0xedb88320u & (0u - (Crc & 1u)));
      }
    } else if (Length) {
      if (Length < 256) {
        DEBUG ((DEBUG_ERROR, "[G7GPU] rx=%u frames=%u active=%u check=%08x\r\n",
                Length, G7PresentedFrames, (UINT32)G7AgxAdmitted, ~Crc));
      }
      Length = 0;
      Crc = ~0u;
    }
  }
}
