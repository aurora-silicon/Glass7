/* SPDX-License-Identifier: MIT
 * Included in AuroraCsmDevices.c. Only the preflighted firmware BSP may
 * enable the device. All register accesses hold the CSM device lock. */
static CSM_U32
G7TriangleRegister (CSM_MACHINE *M, CSM_U32 Off, CSM_BOOL Write, CSM_U32 Value)
{
  G7_TRIANGLE *T = &M->Vga.G7Triangle;
  CSM_U32 Status = M->Vga.G7TriangleState;
  if (!Status) return 0;
  if (!Write) {
    if (Off == G7_TRI_BASE) return G7_TRI_ID;
    if (Off == G7_TRI_STATUS) return Status;
    if (Off == G7_TRI_DONE) return T->sequence;
    if (Status == G7_TRI_READY && Off >= G7_TRI_READBACK &&
        Off < G7_TRI_READBACK + G7_TRI_WORDS * 4u)
      return T->mask[(Off - G7_TRI_READBACK) / 4u];
  } else if (Status == G7_TRI_IDLE || Status == G7_TRI_READY) {
    if (Off == G7_TRI_COLOR) T->color = Value;
    if (Off >= G7_TRI_XY && Off < G7_TRI_XY + 12u)
      T->xy[(Off - G7_TRI_XY) / 4u] = Value;
    if (Off == G7_TRI_REQUEST && Value == T->sequence + 1u && Value <= G7_TRI_MAX_DRAWS) {
      T->sequence = Value;
      M->Vga.G7TriangleState = G7_TRI_PENDING;
    }
  }
  return 0;
}
