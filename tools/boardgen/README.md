# Glass7 ADT Board Profile Generator & Offline Preflight Validator

`tools/boardgen/` extracts validated `glass7.target.v2` board profiles from
Apple Silicon Device Tree (ADT) dumps (`adt-collection`), optionally enriches
them from Linux `arch/arm64/boot/dts/apple`, and validates every profile (plus
optional overlay and shader manifests) against hardware safety invariants before
any build or hardware session.

See [BOARDGEN_FAILURE_MODES.md](BOARDGEN_FAILURE_MODES.md) for the complete
pre-implementation failure model covering redacted ADT fields, `live/` vs
`extracted/27.3/` resolution, 36-bit vs 42-bit `dram-base`, `/arm-io` range0
shifts, MMIO guard collisions (notably M4 Pro/Max `disp0` at `0x400000000`),
ASC wrapper sizes/versions, `iop-gfx-nub` vs `iop-gfx-nub0`, T6050 lowercase
SMC fan keys (`F0md`/`F1md`), MTP transport generations, audio controller
shifts and speaker safety gating, Broadcom vs Centauri/N1 wireless, and
fail-closed `qualification` gating.

## Usage

All external repository paths are supplied explicitly via CLI flags (no local
machine paths are hardcoded anywhere in `tools/boardgen/`):

```sh
# 1. Regenerate all 15 representative M1-M6 board profiles under targets/boards/
python3 -B tools/boardgen/adt_extract.py \
  --adt-dir "$ADT_COLLECTION" \
  --linux-dts-dir "$LINUX/arch/arm64/boot/dts/apple" \
  --out-dir targets/boards \
  --all-representative

# 2. Validate a single board profile and emit a preflight receipt
python3 -B tools/boardgen/preflight.py targets/boards/j516c.json \
  --require-qualified \
  --receipt "$OUT/j516c.preflight.json"

# 3. Run the full E2E verifier (all 15 boards + 13 negative safety injections)
python3 -B tools/boardgen/verify_boardgen.py \
  --adt-dir "$ADT_COLLECTION" \
  --linux-dts-dir "$LINUX/arch/arm64/boot/dts/apple" \
  --out "$OUT/boardgen"
```

## Qualification Boundary

Only `j516c` (T6031, board `0x46`) emits `"qualification": "qualified"`. All
other 14 generated board profiles emit `"qualification": "unverified"` and are
rejected fail-closed whenever `--require-qualified` is passed. Legacy
`targets/j516c.json` (`aura.windows.boot.v1`) remains untouched for backward
compatibility.
