# NT6 x64 Kernel Test-Signing Failure Modes

Documented prior to implementing `testsign-nt6-x64.sh`, the disposable-guest
scripts, and end-to-end verification (per repository `AGENTS.md` policy).

Scope: macOS host signing of NT6 x64 (Windows Vista SP2 x64 / Windows 7 SP1 x64)
kernel-mode drivers (`g7.sys`, `g7net.sys`) using local OpenSSL ephemeral test
certificates and `osslsigncode`, plus supported guest Test Mode installation on
disposable guests only.

---

## FM-01: Private key leakage into a Git repository or guest-facing bundle

- **Failure**: A private key (`*.key`, `*.key.pem`, `*.pfx`, `*.p12`, `*.pvk`) is
  created inside a Git working tree, written inside or overlapping `--out-dir`,
  copied into the guest bundle, or printed to stdout/stderr/receipts.
- **Impact**: Secret exposure in source control or transfer of private signing
  material into a guest VM.
- **Guardrail**:
  - Default to an ephemeral private key directory created under `${TMPDIR:-/tmp}`
    (`chmod 0700`) and deleted automatically on `EXIT` trap.
  - When `--key-dir` is specified, canonicalize paths and fail closed if
    `--key-dir` (or any parent) is inside a Git working tree, or if `--key-dir`
    equals, is inside, or contains `--out-dir`.
  - Post-sign audit fails closed if `--out-dir` contains any private key file
    extension or any PEM `PRIVATE KEY` block.
- **E2E check**:
  - Attempt `--key-dir` inside `Glass7/` -> must exit non-zero and leave no files.
  - Attempt overlapping `--key-dir` and `--out-dir` -> must exit non-zero.
  - Inspect published bundle tree and exported `.cer`/`.pem`/receipts for zero
    private-key material and confirm default ephemeral key directory is removed
    on exit.

## FM-02: Lax permissions on private key files or directories

- **Failure**: Private key files are created with a default umask (e.g. `0644`)
  before being chmodded, or the containing directory is group/world-accessible
  (`0755`), or a reused `--key-dir` has overly permissive modes.
- **Impact**: Local multi-user or process exposure of private key material.
- **Guardrail**:
  - Set `umask 077` before creating private key directories or generating keys.
  - Explicitly `chmod 0700` the private key directory and `chmod 0600` every
    private key file.
  - Stat-check permissions (`0700` dir, `0600` key) after generation and before
    reusing an existing `--key-dir`; fail closed if wider permissions exist.
- **E2E check**:
  - Verify `stat` modes (`700` / `600`) in an isolated `--key-dir` test run.
  - Intentionally widen a test key file to `0644` and invoke `--reuse-key` ->
    must fail closed before signing.

## FM-03: Invalid, non-PE, wrong-architecture, or non-native driver inputs

- **Failure**: Signing a missing/empty file, an x86 (`0x014C`) or ARM64
  (`0xAA64`) binary, a user-mode console/GUI executable (`Subsystem != 1`), or a
  corrupt PE header as `g7.sys` / `g7net.sys`.
- **Impact**: Driver cannot load on NT6 x64 even with a valid signature.
- **Guardrail**:
  - Validate every input before signing: `MZ` + `PE\0\0`, COFF `Machine == 0x8664`
    (AMD64), Optional Header magic `0x020B` (PE32+), `Subsystem == 1`
    (`IMAGE_SUBSYSTEM_NATIVE`), non-zero `SizeOfImage`.
  - Validate post-sign PE header checksum matches recalculated standard PE
    checksum (NT kernel loader enforces valid PE checksums on `.sys` images).
- **E2E check**:
  - Feed a non-PE file and an x86 or user-mode PE32+ console binary -> must fail
    closed with diagnostic before writing outputs.

## FM-04: Pre-existing signature contamination, stale output mixing, or partial writes

- **Failure**: Input `.sys` already carries a foreign embedded signature (causing
  mixed signers under `-nest`), or an existing `--out-dir` retains a stale `.cer`
  or stale `.sys` from an earlier run, or a mid-run error leaves unsigned or
  half-signed binaries in `--out-dir`.
- **Impact**: Guest installs cert A while loading driver signed by cert B, or
  partial bundle is mistakenly deployed.
- **Guardrail**:
  - Stage all artifacts in a temporary directory and move/publish into
    `--out-dir` only after every driver passes signing and verification.
  - Refuse to overwrite a non-empty `--out-dir` unless `--force` is passed; with
    `--force`, replace managed bundle contents cleanly rather than leaving stale
    files.
  - Refuse already-signed inputs (`Certificate Table Size > 0`) unless `--resign`
    is explicitly passed (which strips prior signatures cleanly via
    `osslsigncode remove-signature` before signing).
- **E2E check**:
  - Re-run against an existing `--out-dir` without `--force` -> must fail closed.
  - Feed an already-signed `.sys` without `--resign` -> must fail closed; with
    `--resign` -> strips old signature and re-signs cleanly.

## FM-05: X.509 certificate profile incompatible with NT6 x64 KMCS or OpenSSL verification

- **Failure**: Generated test certificate omits `extendedKeyUsage = codeSigning`
  (`1.3.6.1.5.5.7.3.3`), omits `digitalSignature`, omits `CA:TRUE`/`keyCertSign`
  on a self-signed root anchor, uses ECDSA (unsupported by NT 6.0/6.1 `ci.dll`),
  uses an undersized RSA key (< 2048 bits), or uses an unintended CA/internet key.
- **Impact**: `osslsigncode verify -CAfile` or Windows NT6 `ci.dll` / `certutil`
  rejects the certificate chain.
- **Guardrail**:
  - Generate local RSA-2048 self-signed X.509v3 certificate with:
    - `basicConstraints = critical, CA:TRUE, pathlen:0`
    - `keyUsage = critical, digitalSignature, keyCertSign`
    - `extendedKeyUsage = codeSigning`
    - `subjectKeyIdentifier = hash`
    - `authorityKeyIdentifier = keyid:always`
  - Explicitly inspect generated certificate fields before signing.
- **E2E check**:
  - Verify exported `.cer` parses cleanly in DER format, exposes RSA 2048,
    `CA:TRUE`, `Digital Signature`, `Certificate Sign`, and `Code Signing` EKU,
    and passes `osslsigncode verify -CAfile`.

## FM-06: NT6 x64 SHA-1 vs SHA-256 algorithm compatibility and missing page hashes

- **Failure**:
  - Signing with SHA-256 only fails on unpatched Windows Vista SP2 x64 (NT 6.0)
    and unpatched Windows 7 SP1 x64 (NT 6.1 without KB3033929/KB4474419) with
    `STATUS_INVALID_IMAGE_HASH` (`0xC0000428`) / Code 52.
  - Nesting SHA-1 after SHA-256 (wrong order) breaks legacy NT6 parsers that only
    inspect signature index 0.
  - Omitting `-ph` (PE page hashes) can break KMCS page-hash verification on
    kernel drivers (especially boot-start drivers).
  - Using a SHA-1-signed certificate (`--cert-digest sha1`) is rejected by OpenSSL
    3+/4+ default `SECLEVEL=2` during host `osslsigncode verify` unless handled
    transparently without weakening host OpenSSL policy.
  - Contacting external/internet timestamp servers violates offline/no-internet-keys
    constraints.
- **Guardrail**:
  - Default `--sign-mode dual`: sign SHA-1 primary (`-h sha1 -ph`, index 0) first,
    then nest SHA-256 (`-h sha256 -ph -nest`, index 1), always offline (no `-t` /
    `-ts` URLs).
  - Also support `--sign-mode sha256` (Win7 SP1 + KB3033929/KB4474419 or newer
    NT6) and `--sign-mode sha1` (legacy unpatched Vista SP2 / Win7 SP1).
  - Default `--cert-digest sha256` so host `osslsigncode verify` passes cleanly
    under unmodified OpenSSL 3/4 host policy; document the NT6 KB3033929 caveat
    and provide explicit opt-in `--cert-digest sha1` if an unpatched Vista SP2 /
    Win7 SP1 guest strictly requires a SHA-1-signed self-signed cert (never
    modifying host OpenSSL config).
- **E2E check**:
  - Confirm dual-signed `g7.sys` and `g7net.sys` carry both index 0 (SHA-1 + page
    hashes) and index 1 (SHA-256 + page hashes) and pass verification on macOS
    without weakening any host policy.

## FM-07: Verification illusion (unverified digest, untrusted signer, or undetected tampering)

- **Failure**: Script checks only exit code of `osslsigncode sign`, ignores
  `-CAfile` or `-require-leaf-hash`, verifies only index 0 in dual mode, or does
  not check PE checksum integrity.
- **Impact**: Corrupted or wrongly signed drivers pass silently.
- **Guardrail**:
  - Verify every signature index (`-index 0`, and `-index 1` when dual-signed)
    with `osslsigncode verify -CAfile <public.pem> -require-leaf-hash sha256:<der_sha256> -ignore-cdp -ignore-crl -verbose`.
  - Assert `Signature verification: ok`, matching `Current message digest` and
    `Calculated message digest`, and recalculated PE32+ header checksum equality.
- **E2E check**:
  - Flip one byte inside the `.text` section of a copy of signed `g7.sys` ->
    `osslsigncode verify` must fail non-zero.
  - Verify signed `g7.sys` against an unrelated test certificate `-CAfile` ->
    `osslsigncode verify` must fail non-zero.

## FM-08: macOS tool resolution / LibreSSL incompatibility

- **Failure**: macOS `/usr/bin/openssl` is LibreSSL, whose CLI flags differ from
  OpenSSL 3/4; or Homebrew binaries in `/opt/homebrew/bin` are missed under a
  restricted `PATH`.
- **Impact**: Certificate generation fails or silently drops X.509v3 extensions.
- **Guardrail**:
  - Probe `$OPENSSL`, `/opt/homebrew/bin/openssl`,
    `/opt/homebrew/opt/openssl@3/bin/openssl`, `/usr/local/bin/openssl`, and
    `PATH` for OpenSSL (rejecting LibreSSL cleanly with an actionable error).
  - Probe `$OSSLSIGNCODE`, `/opt/homebrew/bin/osslsigncode`,
    `/usr/local/bin/osslsigncode`, and `PATH`.
  - Use explicit OpenSSL `-config` files rather than fragile version-specific
    one-liners.
- **E2E check**:
  - Run script with default environment and verify resolved tool paths and
    versions are recorded in the receipt.

## FM-09: Unsafe disposable-guest installation or policy weakening

- **Failure**:
  - Guest install script runs accidentally on a non-disposable Windows host or
    Windows 10/11 machine.
  - Uses unsupported/weakened boot options (`nointegritychecks`, DSE bypasses)
    instead of supported `bcdedit /set testsigning on`.
  - Uses PowerShell `Import-Certificate` (absent on Windows Vista and Windows 7).
  - Installs `.cer` only into `Root` and omits `TrustedPublisher`.
  - Fails to check `.cer` thumbprint or guest clock vs certificate validity.
  - Lacks clean rollback/uninstall procedure.
- **Guardrail**:
  - Ship CRLF `.cmd` scripts (`install-guest-testsign.cmd` and
    `uninstall-guest-testsign.cmd`) using only NT6 inbox tools (`certutil.exe`,
    `bcdedit.exe`, `reg.exe`, `net.exe`).
  - Require explicit `--disposable-nt6-x64-guest` flag, Administrator elevation,
    AMD64 architecture, and NT `6.x` (`6.0`/`6.1`/`6.2`/`6.3`) OS version check.
  - Verify `.cer` SHA-1 thumbprint against `cert\thumbprints.txt` before
    installing into both `LocalMachine\Root` and `LocalMachine\TrustedPublisher`.
  - Execute ONLY `bcdedit /set testsigning on` (never `nointegritychecks`).
  - Remind operator to confirm guest system clock is within certificate
    `NotBefore`..`NotAfter` and reboot.
- **E2E check**:
  - Validate generated `.cmd` scripts have CRLF line endings, contain zero
    `nointegritychecks`/bypass tokens, pin the exact SHA-1 thumbprint of the
    emitted `.cer`, and pass static structural inspection. (On-guest execution
    remains a separate disposable-guest validation step per `Glass7/AGENTS.md`.)

## FM-10: Receipt identifier leakage or non-repeatable artifacts

- **Failure**: Verification receipt leaks host username, hostname, serial
  numbers, or private key bytes; or omits commit, tool versions, hashes, and
  execution scope (`host-cross-sign-and-verify` vs `on-device`).
- **Impact**: Unsafe to share diagnostics or unable to audit/reproduce signing.
- **Guardrail**:
  - Record sanitized metadata only: UTC timestamp, Git commit (when available),
    host OS version & arch, OpenSSL/`osslsigncode` versions, explicit execution
    class (`host-cross-sign-and-verify`, noting guest boot verification is
    separate), public cert fields, input/output SHA-256 digests, PE header/checksum
    audit, and per-index verification results.
  - Never record host usernames, private key paths, or key material in receipts.
  - Emit `SHA256SUMS.txt` covering all public bundle files.
- **E2E check**:
  - Inspect generated `verification-receipt.json`, `verification-receipt.txt`,
    and `SHA256SUMS.txt` for completeness, checksum match, and absence of host
    username/private-key material.
