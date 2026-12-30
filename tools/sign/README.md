# Glass7 NT6 x64 Kernel Test-Signing Tools (macOS)

Reusable macOS host tooling for standard Windows kernel-mode test-signing of
NT6 x64 drivers (`g7.sys` and `g7net.sys`) intended **exclusively for
disposable x64 guests running Windows Vista SP2, 7 SP1 or 8.1**.

See [FAILURE-MODES.md](FAILURE-MODES.md) for the pre-implementation failure
mode analysis and guardrails enforced by these scripts.

## Safety & Policy Boundaries

- **Offline local test keys only**: generates local RSA-2048 OpenSSL X.509v3
  test certificates with no internet keys and no remote timestamp servers.
- **Private key isolation**: private keys are created under `umask 077` in a
  `chmod 700` directory with `chmod 600` file permissions, strictly outside all
  Git repositories and disjoint from `--out-dir`. By default, the key is
  ephemeral and deleted automatically when the script exits.
- **Supported guest Test Mode only**: disposable guests enable standard
  `bcdedit /set testsigning on` and trust ONLY the exported public `.cer` in
  `LocalMachine\Root` and `LocalMachine\TrustedPublisher`. Never use
  `nointegritychecks`, DSE bypasses, or host policy modifications.
- **Disposable guests only**: keep physical storage inaccessible to
  experimental guests and never run the guest scripts on a host or production
  Windows installation.

## macOS Host Prerequisites

- OpenSSL 3.x or 4.x (e.g., Homebrew `openssl@3`; macOS `/usr/bin/openssl`
  LibreSSL is rejected automatically)
- `osslsigncode` (e.g., Homebrew `osslsigncode`)
- `python3`

## Usage on macOS

### 1. Default ephemeral test certificate (recommended)

Signs `g7.sys` and `g7net.sys` from `<unsigned-dir>` using a fresh ephemeral
private key (automatically deleted on exit) and writes a self-contained,
public-only guest bundle and verification receipt to `<out-dir>`:

```sh
tools/sign/testsign-nt6-x64.sh \
  --in-dir /path/to/unsigned-x64-drivers \
  --out-dir /path/to/private/output/bundle
```

Or pass individual `.sys` paths explicitly:

```sh
tools/sign/testsign-nt6-x64.sh \
  --input /path/to/g7.sys \
  --input /path/to/g7net.sys \
  --out-dir /path/to/private/output/bundle
```

### 2. Optional session-scoped isolated key directory (outside all Git repos)

If iterating rapidly on a single disposable guest snapshot without re-installing
`.cer` on every rebuild, store the private key in a dedicated directory outside
any Git repository and disjoint from `--out-dir`:

```sh
# First build: generates mode 700 dir + mode 600 key outside Git
tools/sign/testsign-nt6-x64.sh \
  --in-dir /path/to/unsigned-x64-drivers \
  --key-dir /path/outside/repo/session-key \
  --out-dir /path/outside/repo/bundle-r1

# Subsequent rebuild: reuses verified 700/600 key
tools/sign/testsign-nt6-x64.sh \
  --in-dir /path/to/unsigned-x64-drivers \
  --key-dir /path/outside/repo/session-key \
  --reuse-key \
  --out-dir /path/outside/repo/bundle-r2
```

### 3. Signing Modes & NT6 x64 Compatibility

- `--sign-mode dual` (**default**): applies a primary SHA-1 Authenticode
  signature (`-h sha1 -ph`, index 0) followed by a nested SHA-256 signature
  (`-h sha256 -ph -nest`, index 1), both with PE page hashes (`-ph`).
- `--sign-mode sha256`: single SHA-256 signature with `-ph` (Windows 7 SP1 x64
  with KB3033929/KB4474419 and newer NT6).
- `--sign-mode sha1`: single SHA-1 signature with `-ph` (legacy unpatched
  Vista SP2 / Win7 SP1).

### Original Vista SP2 and Windows 7 SP1 media

On both disposable installations, a single SHA-1 file signature with a SHA-256
self-signed test certificate gave service error 577. Holding the unsigned driver
and file digest constant and using a SHA-1 test certificate allowed the driver
to reach device detection in offline QEMU. It returned error 20 there because
the Apple firmware identity was absent. A PE success alone misses this issue.

For these original images only, use the explicit lab preset
`--legacy-testsign vista` or `--legacy-testsign win7` with
[`bundle.py`](../lab/bundle.py). It requests `--sign-mode sha1 --cert-digest sha1`
from the signer. Keep the disposable test key private and never trust it on
the host. If the host verifier rejects the bundle, stop and retain the default
host policy. The default bundle keeps the SHA-256 certificate.

## Bundle Layout (`--out-dir`)

Every published `--out-dir` contains public artifacts only (verified to contain
zero private key material):

- `drivers/g7.sys`, `drivers/g7net.sys` — signed, checksum-verified NT6 x64 drivers
- `cert/glass7-testsign.cer` — public DER X.509 certificate for Windows `certutil`
- `cert/glass7-testsign.pem` — public PEM X.509 certificate for `osslsigncode verify`
- `cert/thumbprints.txt` — pinned SHA-1 and SHA-256 thumbprints and validity window
- `guest/install-guest-testsign.cmd` — disposable-guest installer (NT 6.x x64 only)
- `guest/uninstall-guest-testsign.cmd` — disposable-guest rollback script
- `guest/GUEST-INSTALL.txt` — offline guest setup instructions
- `verification-receipt.json` & `verification-receipt.txt` — sanitized signing & verification receipt
- `SHA256SUMS.txt` — SHA-256 checksums for all bundle files

## Disposable guest installation on NT 6.0 through 6.3 x64

Copy the `--out-dir` bundle (never any private key!) onto the disposable guest,
open an elevated 64-bit Command Prompt inside `guest\`, verify the guest clock
falls inside the certificate validity window, and run:

```bat
install-guest-testsign.cmd --disposable-nt6-x64-guest
```

Then reboot the disposable guest. Confirm the `Test Mode` watermark and
`bcdedit /enum {current}` (`testsigning Yes`) before loading `g7.sys` or
`g7net.sys`.

To roll back inside the disposable guest:

```bat
uninstall-guest-testsign.cmd --disposable-nt6-x64-guest
```

Then reboot.
