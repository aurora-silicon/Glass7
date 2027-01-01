/* SPDX-License-Identifier: MIT
 * Accessed under the device lock. Each accepted doorbell snapshots its
 * command. Retiring a fence alone never frees the corresponding slot. */
static CSM_U32
G7TriangleRegister (CSM_MACHINE *M, CSM_U32 Off, CSM_BOOL Write, CSM_U32 Value)
{
  G7_TRI_QUEUE *Q = &M->Vga.G7Triangle;
  G7_TRI_COMMAND *C = &Q->staging;
  CSM_U32 Status = M->Vga.G7TriangleState;
  if (!Status) return 0;
  if (!Write && Off == G7_TRI_STATUS) return Status;
  if (Status == G7_TRI_FAULT) return 0;
  if (!Write) {
    if (Off == G7_TRI_BASE) return G7_TRI_ID;
#if defined(G7_PINNED_SM2) || defined(AURORA_CSM_HOST)
    if (Off == G7_TRI_PROGRAM) return G7_TRI_SM2;
    if (Off == G7_TRI_SCALE_CAP) return G7_TRI_SCALED;
#endif
    if (Off == G7_TRI_REQUEST) return Q->submitted;
    if (Off == G7_TRI_DONE) return Q->retired;
    if (Off == G7_TRI_AVAILABLE)
      return Q->submitted < G7_TRI_MAX_FENCES && Q->primitives < G7_TRI_MAX_DRAWS &&
             !Q->slots[G7_TRI_SLOT(Q->submitted + 1u)].cmd.sequence
             ? G7_TRI_MAX_DRAWS - Q->primitives : 0;
    if (!Q->selected || Q->selected > Q->retired) return 0;
    CSM_U32 Slot = G7_TRI_SLOT(Q->selected);
    G7_TRIANGLE *T = &Q->slots[Slot];
    if (T->cmd.sequence != Q->selected) return 0;
    if (Off == G7_TRI_SELECT) return Q->selected;
    if (Off >= G7_TRI_PRESENT && Off < G7_TRI_PRESENT + G7_TRI_WORDS / 8u)
      return Q->present[Slot][(Off - G7_TRI_PRESENT) / 4u];
    if (Off >= G7_TRI_READBACK && Off < G7_TRI_READBACK + G7_TRI_WORDS * 4u)
      return T->mask[(Off - G7_TRI_READBACK) / 4u];
    return 0;
  }
  if (Off == G7_TRI_SELECT) Q->selected = Value;
  if (Off == G7_TRI_RELEASE && Value && Value <= Q->retired &&
      Q->slots[G7_TRI_SLOT(Value)].cmd.sequence == Value)
    Q->slots[G7_TRI_SLOT(Value)].cmd.sequence = 0;
  if (Off == G7_TRI_COLOR) C->color = Value;
  if (Off == G7_TRI_PROGRAM) C->program = Value;
  if (Off == G7_TRI_DIFFUSE) C->diffuse = Value;
  if (Off == G7_TRI_ADD) C->add = Value;
  if (Off == G7_TRI_COUNT) C->count = Value;
  if (Off >= G7_TRI_XY && Off < G7_TRI_XY + sizeof(C->xy))
    C->xy[(Off - G7_TRI_XY) / 4u] = Value;
  if (Off == G7_TRI_REQUEST && Value == Q->submitted + 1u && Value <= G7_TRI_MAX_FENCES &&
      C->count && C->count <= G7_TRI_BATCH && C->count <= G7_TRI_MAX_DRAWS - Q->primitives &&
      (C->color >> 24) == 255u && !Q->slots[G7_TRI_SLOT(Value)].cmd.sequence) {
    for (CSM_U32 i = 0; i < 3u * C->count; ++i)
      if (!G7_TRI_XY_OK(C->xy[i])) return 0;
    if (!G7_TRI_PROGRAM_OK(C)) return 0;
#if !defined(G7_PINNED_SM2) && !defined(AURORA_CSM_HOST)
    if (C->program) return 0;
#endif
    C->magic = G7_TRI_ID;
    C->sequence = Value;
    Q->slots[G7_TRI_SLOT(Value)].cmd = *C;
    Q->submitted = Value;
    Q->primitives += C->count;
    C->count = C->program = C->diffuse = C->add = 0;
    if (Value - Q->retired > Q->peak) Q->peak = Value - Q->retired;
    if (Status != G7_TRI_BUSY) M->Vga.G7TriangleState = G7_TRI_PENDING;
  }
  return 0;
}
