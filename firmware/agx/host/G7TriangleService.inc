/* SPDX-License-Identifier: MIT */
extern int g7_agx_triangle (G7_TRIANGLE *T);

STATIC VOID G7TriangleService (CSM_MACHINE *M) {
  STATIC G7_TRIANGLE Snapshot;
  if (M->Vga.G7TriangleState != G7_TRI_PENDING) return;
  CsmDevLock (M);
  if (M->Vga.G7TriangleState != G7_TRI_PENDING) {
    CsmDevUnlock (M);
    return;
  }
  M->Vga.G7TriangleState = G7_TRI_BUSY;
  Snapshot = M->Vga.G7Triangle;
  CsmDevUnlock (M);
  int Status = g7_agx_triangle (&Snapshot);
  CsmDevLock (M);
  if (Status == 0) {
    M->Vga.G7Triangle = Snapshot;
    M->Vga.G7TriangleState = G7_TRI_READY;
  } else {
    M->Vga.G7TriangleState = G7_TRI_FAULT;
  }
  CsmDevUnlock (M);
  if (Status != 0) G7PresentAbort ();
}
