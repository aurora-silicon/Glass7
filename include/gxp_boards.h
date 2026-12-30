/* Glass7 supported board admission rules (J516c M3 Max).
 * Adapted from GlassXP (Acelogic) for Glass7. */
#ifndef GLASS7_BOARDS_H
#define GLASS7_BOARDS_H

static __inline int GxpBridgeBoard(unsigned long chip, unsigned long board) {
    return (chip == 0x6031u && board == 0x46u);
}

static __inline int GxpPanelBoard(unsigned long chip, unsigned long board) {
    return (chip == 0x6031u && board == 0x46u);
}

#endif
