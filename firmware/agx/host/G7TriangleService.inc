/* SPDX-License-Identifier: MIT
 * The BSP owns GPU submission. Only one job uses the private GPU surface
 * at a time. Doorbells for other slots remain live during that job. */
extern int g7_agx_triangle (G7_TRIANGLE *T);

STATIC VOID G7TriangleService (CSM_MACHINE *M) {
  G7_TRI_QUEUE *Q = &M->Vga.G7Triangle;
  for (CSM_U32 Job = 0; Job < G7_TRI_SLOTS; ++Job) {
    if (M->Vga.G7TriangleState != G7_TRI_PENDING) return;
    CsmDevLock (M);
    if (M->Vga.G7TriangleState != G7_TRI_PENDING) {
      CsmDevUnlock (M);
      return;
    }
    M->Vga.G7TriangleState = G7_TRI_BUSY;
    CSM_U32 Slot = G7_TRI_SLOT(Q->retired + 1u);
    G7_TRIANGLE *T = &Q->slots[Slot];
    CsmDevUnlock (M);
    int Status = g7_agx_triangle (T);
    if (Status == 0) {
      for (CSM_U32 i = 0; i < G7_TRI_WORDS / 32u; ++i) {
        CSM_U32 Bits = 0;
        for (CSM_U32 b = 0; b < 32; ++b)
          if (T->mask[i * 32u + b]) Bits |= 1u << b;
        Q->present[Slot][i] = Bits;
      }
    }
    CsmDevLock (M);
    if (Status || M->Vga.G7TriangleState != G7_TRI_BUSY) {
      M->Vga.G7TriangleState = G7_TRI_FAULT;
      CsmDevUnlock (M);
      G7PresentAbort ();
      return;
    }
    ++Q->retired;
#ifdef AURORA_CSM_HOST
    fprintf(stderr, "[G7QUEUE] fence=%u primitives=%u peak=%u\n",
            Q->retired, T->cmd.count, Q->peak);
#else
    g7_agx_log ("tri-batch", Q->retired, T->cmd.count, Q->peak);
#endif
    M->Vga.G7TriangleState = Q->retired == Q->submitted ? G7_TRI_READY : G7_TRI_PENDING;
    CsmDevUnlock (M);
  }
}
