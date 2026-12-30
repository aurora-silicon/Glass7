# Working in this repository

- Keep Windows media, keys, firmware, private dumps, DDKs and generated binaries local. Inspect diagnostic artifacts for identifiers before publication.
- Prefer end-to-end tests. Record the commit, OS edition and build, architecture, firmware revision, machine and repeatable steps with a verifiable artifact. Distinguish cross-builds, host emulation and on-device runs.
- Never write unit tests after writing code. Before isolated testing, document the ways it can fail. Preserve coverage for failures that the end-to-end tests miss.
- Use disposable disk copies for bring-up. Keep physical storage inaccessible to experimental guests.

## Unified NT 6 drivers

- Qualify only Vista SP2, Windows 7 SP1 and Windows 8.1 Update x64. Do not require Windows 8.0 media, test runs or a separate driver branch. Preserve NT 6.2 compatibility handling where Windows 8.1 can report an older version.
- Keep one shared implementation for Vista SP2, Windows 7 SP1 and Windows 8.1 Update x64. Use the oldest compatible WDK interfaces and check any newer optional APIs at runtime. Keep x86 inventory diagnostics separate from x64 kernel driver claims.
- Treat J516c as the first hardware target. Gate model-specific features on actual chip, board, and live capabilities. For a new board, verify the firmware handoff and ADT, then update the board table and the corresponding hardware tests. Do not enable a different model by renaming it.
- Keep the tree independently buildable from a pinned public Mu export. Avoid paths into sibling Glass projects or private lab directories. Keep x64 driver signing local to disposable guests and never change host trust or signing policies.
- Distinguish firmware progress, Windows PE user mode, an installed desktop and working devices. A successful scan does not establish association or a DHCP lease. Keep profile data, radio identifiers, IP addresses and screenshots of joined sessions out of all public artifacts.
