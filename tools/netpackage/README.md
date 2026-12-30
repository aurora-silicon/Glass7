# Glass7 NT6 AMD64 Disposable-Guest Signed Network Package Workflow

Repeatable macOS host tooling that produces a standard NT 6.0–6.3 AMD64
(**Windows Vista SP2, Windows 7 SP1, and Windows 8.1 x64**) PnP
network driver package (`g7net.sys`, `g7net.inf`, `g7net.cat`) signed with a
fresh local disposable test certificate for **disposable guests running in
supported Windows Test Mode only**.

See [FAILURE_MODES.md](FAILURE_MODES.md) for the pre-implementation failure
mode analysis and enforced guardrails.

## Isolation & Safety Guarantees

- **Zero shared/source mutation**: compiles `drivers/network/g7net.sys` into an
  isolated temporary directory (`OUT_DIR=<temp>`) without touching `build/x64`,
  `drivers/network`, `tools/sign`, sibling repositories, or Git state.
- **Project disposable certificate generator**: delegates test key/cert
  generation and `g7net.sys` dual signing directly to
  [testsign-nt6-x64.sh](../sign/testsign-nt6-x64.sh) with an isolated
  `chmod 700` private key directory outside all Git repositories and disjoint
  from `--out-dir`, wiped automatically on exit by default.
- **No host trust changes, no internet keys, no bypasses**: never touches macOS
  Keychain or OpenSSL policies, never contacts remote timestamp servers, never
  uses `nointegritychecks` / DSE bypasses / `/ForceUnsigned`.

## Prerequisites (macOS Host)

- `x86_64-w64-mingw32-gcc` (when building `g7net.sys` fresh from `drivers/network`)
- OpenSSL 3.x/4.x (Homebrew `openssl@3` or `openssl@4`; LibreSSL is rejected)
- `osslsigncode` (Homebrew `osslsigncode`)
- `python3` (standard library only)
- Optional: Microsoft `Inf2Cat` (`$INF2CAT` or in `PATH`, when running in an
  environment where WDK `Inf2Cat` is available)

## Repeatable Usage

### Build, Sign, and Offline-Verify a Disposable-Guest Network Package

```sh
tools/netpackage/build-netpackage-nt6-x64.sh \
  --out-dir /path/outside/repo/netpackage-bundle \
  --force
```

### Run Full Offline E2E Verification Suite

```sh
python3 tools/netpackage/verify_netpackage_e2e.py \
  --out-root /path/outside/repo/netpackage-e2e
```

## Published Bundle Layout (`--out-dir`, Public Artifacts Only)

- `package/g7net.sys` — Signed PE32+ AMD64 `NATIVE:6.0` NDIS 6.0 driver
  (default dual-signed: SHA-1 primary `-ph` + nested SHA-256 `-ph`, Vista-RTM
  `HAL.DLL` + `NDIS.SYS` import allow-list verified)
- `package/g7net.inf` — Strict ASCII CRLF `NTamd64.6.0` PnP INF with
  `CatalogFile = g7net.cat` matching only AuroraCsm PCnet
  (`PCI\VEN_1022&DEV_2000&SUBSYS_20001022&REV_02` and `PCI\VEN_1022&DEV_2000`)
- `package/g7net.cat` — Signed Windows Security Catalog (`CertificateTrustList`,
  `1.3.6.1.4.1.311.10.1`, Catalog Version 1 default for Vista–8.1 compatibility,
  containing PE SIP member for `g7net.sys`, Flat SIP member for `g7net.inf`,
  and `OS` / `OSAttr` / `HWID1` / `HWID2` / `DRIVERS` attributes)
- `cert/glass7-testsign.cer` & `cert/glass7-testsign.pem` — Public test cert
- `cert/thumbprints.txt` — Pinned SHA-1 and SHA-256 thumbprints and validity
- `guest/install-netpackage-guest.cmd` & `guest/uninstall-netpackage-guest.cmd`
  — Guarded disposable NT 6.0–6.3 x64 guest scripts (`certutil` + `bcdedit /set testsigning on` + inbox `pnputil -i -a`)
- `guest/install-guest-testsign.cmd`, `guest/uninstall-guest-testsign.cmd`,
  `guest/GUEST-INSTALL.txt`
- `wdk-recipe/build-authoritative-cat-wdk.cmd` & `wdk-recipe/g7net.cdf` —
  Authoritative Windows WDK `Inf2Cat.exe` + `signtool.exe` (and `MakeCat.exe`)
  recipe for regenerating/dual-signing `g7net.cat` on a Windows WDK signing host
- `verification-receipt.json`, `verification-receipt.txt`, `SHA256SUMS.txt`

## Authoritative Microsoft WDK `Inf2Cat` Recipe (Windows Signing Host)

Microsoft `Inf2Cat.exe` is not available on macOS. When an authoritative
WDK-generated and dual-signed catalog is needed, copy `package/` (`g7net.inf`
and `g7net.sys`) and `wdk-recipe/` to an isolated Windows WDK Developer Command
Prompt and run:

```bat
wdk-recipe\build-authoritative-cat-wdk.cmd package C:\isolated\disposable-test.pfx <pfx-pass>
```

Under the hood, the recipe executes standard Microsoft WDK commands:

```bat
inf2cat.exe /driver:package /os:Vista_X64,7_X64,8_X64,6_3_X64
signtool.exe sign /v /ph /fd sha1 /f C:\isolated\disposable-test.pfx package\g7net.sys
signtool.exe sign /v /as /ph /fd sha256 /f C:\isolated\disposable-test.pfx package\g7net.sys
signtool.exe sign /v /fd sha1 /f C:\isolated\disposable-test.pfx package\g7net.cat
signtool.exe sign /v /as /fd sha256 /f C:\isolated\disposable-test.pfx package\g7net.cat
signtool.exe verify /v /kp /c package\g7net.cat package\g7net.inf
signtool.exe verify /v /kp /c package\g7net.cat package\g7net.sys
```

## Disposable Guest Installation (Windows Vista SP2 through 8.1 x64)

Copy the published `--out-dir` bundle (never any private key) to a disposable
NT 6.0–6.3 x64 guest with physical storage inaccessible, open an elevated
64-bit Command Prompt inside `guest\`, verify the guest clock is inside the
certificate validity window, and run:

```bat
install-netpackage-guest.cmd --disposable-nt6-x64-guest --prep-testmode
```

Reboot into supported Test Mode (`Test Mode` watermark), then run:

```bat
install-netpackage-guest.cmd --disposable-nt6-x64-guest --install-pnp
```

To roll back:

```bat
uninstall-netpackage-guest.cmd --disposable-nt6-x64-guest
```

Then reboot.

## Limitations

1. **Authoritative Microsoft `Inf2Cat` absent on macOS**: On macOS hosts where
   WDK `Inf2Cat.exe` is not installed, `package/g7net.cat` is generated by the
   offline host ASN.1 `CertificateTrustList` builder (`mkcat_nt6.py`) and
   verified against `osslsigncode` + OpenSSL + full DER inspection. Receipts
   explicitly report `authoritative_inf2cat_used: false`, and `wdk-recipe/`
   provides the authoritative Microsoft WDK `Inf2Cat` + `SignTool` workflow.
2. **Single CMS signature on `.cat` under `osslsigncode 2.16`**: `osslsigncode`
   does not support `-nest` dual signing on `.cat` files (unlike Windows
   `signtool.exe /as`). The workflow defaults to `CatalogVersion=1` +
   `--cat-hash sha1` for uniform Vista–8.1 x64 compatibility while dual-signing
   `g7net.sys` (SHA-1 + nested SHA-256, both with `-ph`). Use `--cat-hash sha256
   --cat-version 2` for Win7+KB3033929/8.1 SHA-256-only catalogs, or run
   `wdk-recipe\build-authoritative-cat-wdk.cmd` for dual-signed catalogs.
3. **Unpatched Vista SP2 / Win7 SP1 x64 self-signed cert caveat**: Default
   `--cert-digest sha256` verifies cleanly under unmodified macOS OpenSSL 3/4
   policies and Windows 7 SP1 + KB3033929 / Windows 8.1. If an unpatched
   Vista SP2 or Win7 SP1 guest rejects a SHA-256 self-signed test cert with
   Code 52 / `0xC0000428`, apply KB3033929 (Win7) or re-run with
   `--sign-mode sha1 --cat-hash sha1 --cert-digest sha1`.
4. **Offline host verification only**: No live Windows guest disk modification,
   boot, PnP bind, or network/hardware test is performed by these host scripts;
   `guest_pnp_boot_verified` is explicitly recorded as `false`.
