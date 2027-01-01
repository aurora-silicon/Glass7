// SPDX-License-Identifier: MIT
// Narrowly scoped Windows 7 x64 Glass7 G7VBE display health and update API.
#ifndef GLASS7_DISPLAY_UPDATE_H
#define GLASS7_DISPLAY_UPDATE_H

/*
 * Maximum ASCII payload length written to `out`, excluding the trailing NUL.
 * Callers must provide a buffer of at least (DISPLAY_OUT_MAX + 1) bytes.
 */
#define DISPLAY_OUT_MAX 150u

/*
 * Stage numbers reported in the `stage=<unsigned>` field on failure (0 = ok).
 */
#define DISPLAY_STAGE_OK        0u
#define DISPLAY_STAGE_OS        1u  /* Not Windows 7 (NT 6.1) x64 */
#define DISPLAY_STAGE_ADMIN     2u  /* Missing Administrator elevation */
#define DISPLAY_STAGE_DEVICE    3u  /* Missing or ambiguous PCI\VEN_1234&DEV_1111 */
#define DISPLAY_STAGE_DRIVER    4u  /* Not previously installed Glass7 G7VBE/g7disp */
#define DISPLAY_STAGE_INST_SIG  5u  /* Installed package catalog/file trust failed */
#define DISPLAY_STAGE_STAGE_FS  6u  /* Fixed staged dir/files missing, link, or ACL */
#define DISPLAY_STAGE_STAGE_INF 7u  /* Staged g7vbe.inf failed scope validation */
#define DISPLAY_STAGE_STAGE_SIG 8u  /* Staged package catalog/file trust failed */
#define DISPLAY_STAGE_UPDATE    9u  /* UpdateDriverForPlugAndPlayDevicesW failed */
#define DISPLAY_STAGE_POST      10u /* Post-update / live PnP health problem */

/*
 * Inspect the live Windows 7 x64 Glass7 G7VBE display adapter and installed
 * package trust state. Writes plain ASCII `key=unsigneddecimal` fields
 * (at most DISPLAY_OUT_MAX bytes plus NUL) into `out`.
 */
void display_status(char *out);

/*
 * Validate the installed Glass7 G7VBE package and the 4 fixed staged files
 * under C:\Program Files\Glass7 Control\Display, then update the previously
 * installed PCI\VEN_1234&DEV_1111 display adapter via documented Windows PnP
 * APIs without adding trust, bypassing trust, running external commands, or
 * restarting automatically. Writes plain ASCII `key=unsigneddecimal` fields
 * (at most DISPLAY_OUT_MAX bytes plus NUL) into `out`.
 */
void display_update(char *out);

#endif /* GLASS7_DISPLAY_UPDATE_H */
