// SPDX-License-Identifier: MIT
// Bench only. COM1 is independent of ConIn, UEFI debug output and the exit chord.
// Producers on any vCPU already hold CsmDevLock. Only the BSP pumps USB, outside
// that lock, in the same firmware context as input polling.
STATIC UINT8  G7Tx[1024];
STATIC UINT32 G7TxHead, G7TxTail;
STATIC UINT64 G7Rx;
STATIC UINT32 G7RxCount;

STATIC void UefiSerialOut (void *Ctx, CSM_U8 Byte) {
  (void)Ctx;
  UINT32 Head = __atomic_load_n (&G7TxHead, __ATOMIC_RELAXED);
  if (Head - __atomic_load_n (&G7TxTail, __ATOMIC_ACQUIRE) < sizeof (G7Tx)) {
    G7Tx[Head % sizeof (G7Tx)] = Byte;
    __atomic_store_n (&G7TxHead, Head + 1u, __ATOMIC_RELEASE);
  }
}

STATIC CSM_BOOL UefiSerialIn (void *Ctx, CSM_U8 *OutByte) {
  (void)Ctx;
  if (!G7RxCount || CsmGetVcpuId () != 0u) {
    return CSM_FALSE;
  }
  *OutByte = (UINT8)G7Rx;
  G7Rx >>= 8;
  G7RxCount--;
  return CSM_TRUE;
}

STATIC VOID G7PumpConsole (VOID) {
  ARM_HVC_ARGS Args;
  UINT32 Tail = __atomic_load_n (&G7TxTail, __ATOMIC_RELAXED);
  UINT32 Available = __atomic_load_n (&G7TxHead, __ATOMIC_ACQUIRE) - Tail;
  UINT32 Size = Available < 8 ? Available : 8;
  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = AURORA_CSM_CTL_MAGIC;
  Args.Arg1 = 0x47374331; // G7C1
  Args.Arg2 = Size | (G7RxCount == 0 ? 0x100u : 0u);
  for (UINT32 I = 0; I < Size; ++I) {
    Args.Arg3 |= (UINT64)G7Tx[(Tail + I) % sizeof (G7Tx)] << (8 * I);
  }
  ArmCallHvc (&Args);
  if (Args.Arg0 == AURORA_CSM_CTL_ACK && Args.Arg1 <= Size && Args.Arg2 <= 8) {
    __atomic_store_n (&G7TxTail, Tail + (UINT32)Args.Arg1, __ATOMIC_RELEASE);
    if (Args.Arg2 && !G7RxCount) {
      G7Rx = Args.Arg3;
      G7RxCount = (UINT32)Args.Arg2;
    }
  }
}
