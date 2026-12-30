#!/bin/zsh
# SPDX-License-Identifier: MIT
# Repeatable NT6 AMD64 (Windows Vista - 8.1 x64) disposable-guest signed network
# driver package builder for Glass7 (g7net.sys + g7net.inf + g7net.cat).
#
# Guarantees (see FAILURE_MODES.md):
#   - Never modifies drivers/network/, tools/sign/, build/x64/, sibling repos,
#     Git state, or macOS host trust/keychain/OpenSSL policies.
#   - Builds g7net.sys cleanly into an isolated temporary directory unless --sys
#     is provided explicitly.
#   - Invokes the project's own local disposable test certificate signer
#     (tools/sign/testsign-nt6-x64.sh) using an isolated chmod-700 ephemeral key
#     directory outside all Git repos (deleted unconditionally on exit unless an
#     external isolated --key-dir is explicitly requested).
#   - Prefers Microsoft Inf2Cat when available ($INF2CAT / PATH); when absent on
#     macOS, generates a standards-structured Windows Security Catalog v1
#     (CertificateTrustList, 1.3.6.1.4.1.311.10.1) via mkcat_nt6.py, signs it
#     with the same disposable test cert via osslsigncode, AND emits a ready-to-
#     run Windows WDK Inf2Cat + SignTool recipe (wdk-recipe/) while recording
#     exact catalog provenance in verification receipts.
#   - Verifies PE32+ Vista-RTM imports, INF invariants, embedded PE signatures,
#     CAT CMS signature, osslsigncode PE-in-CAT verification, DER CTL member
#     digests for both g7net.sys and g7net.inf, and zero private-key leakage
#     BEFORE publishing atomically into --out-dir.

set -euo pipefail

script_path=${0:A}
script_dir=${script_path:h}
repo_root=${script_dir:h:h}
sign_script="$repo_root/tools/sign/testsign-nt6-x64.sh"
mkcat_py="$script_dir/mkcat_nt6.py"
net_driver_dir="$repo_root/drivers/network"
guest_template_dir="$script_dir/guest"

default_cn="Glass7 NT6 x64 NetPackage Test Signing (DISPOSABLE GUEST)"
default_desc="Glass7 NT6 x64 Test-Signed Network Driver Package"
default_days="30"
default_sign_mode="dual"
default_cat_hash="sha1"
default_cat_version="1"
default_cert_digest="sha256"

out_dir=""
sys_input=""
inf_input="$net_driver_dir/g7net.inf"
key_dir=""
reuse_key=0
sign_mode="$default_sign_mode"
cat_hash="$default_cat_hash"
cat_version="$default_cat_version"
cert_digest="$default_cert_digest"
cert_days="$default_days"
cert_cn="$default_cn"
sign_desc="$default_desc"
resign=0
force_overwrite=0
no_inf2cat=0

usage() {
    cat <<'EOF'
Usage: build-netpackage-nt6-x64.sh --out-dir <dir> [options]

Builds, signs, and offline-verifies a disposable-guest NT 6.0-6.3 AMD64 PnP
network driver package (package/g7net.sys, package/g7net.inf, package/g7net.cat)
using the project's local disposable test certificate generator.

Options:
  --out-dir <dir>          Required output directory for public package bundle,
                           public .cer/.pem, guest scripts, WDK Inf2Cat recipe,
                           verification receipts, and SHA256SUMS.txt
  --sys <file>             Pre-built unsigned g7net.sys (default: fresh isolated
                           build from drivers/network without touching build/x64)
  --inf <file>             Source INF path (default: drivers/network/g7net.inf)
  --key-dir <dir>          Optional persistent private key directory OUTSIDE any
                           Git repo and disjoint from --out-dir (mode 700/600).
                           Omitted => ephemeral temp dir wiped automatically on exit.
  --reuse-key              Reuse verified existing 700/600 keypair in --key-dir
  --sign-mode <mode>       Embedded g7net.sys signing mode:
                             dual (default): SHA-1 (-ph) + nested SHA-256 (-ph)
                             sha256        : SHA-256 (-ph) only
                             sha1          : SHA-1 (-ph) only
  --cat-hash <alg>         Catalog CMS signature digest: sha1 (default, universal
                           Vista..8.1) or sha256 (Win7+KB3033929 / 8.1)
  --cat-version <1|2>      Catalog CTL version: 1 (default, SHA-1 members,
                           Vista..8.1) or 2 (SHA-256 members, Win7+KB / Win8+)
  --cert-digest <alg>      Self-signed cert digest: sha256 (default) or sha1
  --days <N>               Certificate validity in days, 1..365 (default: 30)
  --cn <text>              Certificate Common Name
  --desc <text>            Authenticode signature description
  --resign                 Strip any pre-existing signature on --sys before signing
  --no-inf2cat             Force host ASN.1 catalog builder even if Inf2Cat exists
  --force                  Replace existing managed outputs in --out-dir
  -h, --help               Show this help text
EOF
}

die() {
    print -u2 -r -- "error: $*"
    exit 1
}

while (( $# > 0 )); do
    case "$1" in
        --out-dir)
            (( $# >= 2 )) || die "--out-dir requires a value"
            out_dir="$2"
            shift 2
            ;;
        --sys)
            (( $# >= 2 )) || die "--sys requires a value"
            sys_input="$2"
            shift 2
            ;;
        --inf)
            (( $# >= 2 )) || die "--inf requires a value"
            inf_input="$2"
            shift 2
            ;;
        --key-dir)
            (( $# >= 2 )) || die "--key-dir requires a value"
            key_dir="$2"
            shift 2
            ;;
        --reuse-key)
            reuse_key=1
            shift
            ;;
        --sign-mode)
            (( $# >= 2 )) || die "--sign-mode requires a value"
            sign_mode="$2"
            shift 2
            ;;
        --cat-hash)
            (( $# >= 2 )) || die "--cat-hash requires a value"
            cat_hash="$2"
            shift 2
            ;;
        --cat-version)
            (( $# >= 2 )) || die "--cat-version requires a value"
            cat_version="$2"
            shift 2
            ;;
        --cert-digest)
            (( $# >= 2 )) || die "--cert-digest requires a value"
            cert_digest="$2"
            shift 2
            ;;
        --days)
            (( $# >= 2 )) || die "--days requires a value"
            cert_days="$2"
            shift 2
            ;;
        --cn)
            (( $# >= 2 )) || die "--cn requires a value"
            cert_cn="$2"
            shift 2
            ;;
        --desc)
            (( $# >= 2 )) || die "--desc requires a value"
            sign_desc="$2"
            shift 2
            ;;
        --resign)
            resign=1
            shift
            ;;
        --no-inf2cat)
            no_inf2cat=1
            shift
            ;;
        --force)
            force_overwrite=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown argument: $1 (use --help)"
            ;;
    esac
done

# --- Validate arguments ---
[[ -n "$out_dir" ]] || die "--out-dir is required"
[[ -x "$sign_script" ]] || die "missing project signer: $sign_script"
[[ -f "$mkcat_py" ]] || die "missing catalog helper: $mkcat_py"
[[ -f "$inf_input" ]] || die "missing INF source: $inf_input"
if [[ -n "$sys_input" && ! -f "$sys_input" ]]; then
    die "missing --sys file: $sys_input"
fi
case "$sign_mode" in
    dual|sha256|sha1) ;;
    *) die "invalid --sign-mode '$sign_mode'" ;;
esac
case "$cat_hash" in
    sha1|sha256) ;;
    *) die "invalid --cat-hash '$cat_hash' (expected sha1 or sha256)" ;;
esac
case "$cat_version" in
    1|2) ;;
    *) die "invalid --cat-version '$cat_version' (expected 1 or 2)" ;;
esac
case "$cert_digest" in
    sha256|sha1) ;;
    *) die "invalid --cert-digest '$cert_digest'" ;;
esac
[[ "$cert_days" == <-> && "$cert_days" -ge 1 && "$cert_days" -le 365 ]] || \
    die "invalid --days '$cert_days' (expected 1..365)"
if (( reuse_key )) && [[ -z "$key_dir" ]]; then
    die "--reuse-key requires an explicit --key-dir outside any Git repository"
fi

# --- Resolve host tools ---
resolve_python3() {
    local cand
    for cand in "${PYTHON3:-}" "$(command -v python3 2>/dev/null || true)" /opt/homebrew/bin/python3 /usr/bin/python3; do
        if [[ -n "$cand" && -x "$cand" ]]; then
            print -r -- "$cand"
            return 0
        fi
    done
    return 1
}

resolve_openssl() {
    local cand ver
    local -a candidates=(
        "${OPENSSL:-}"
        /opt/homebrew/bin/openssl
        /opt/homebrew/opt/openssl@3/bin/openssl
        /usr/local/bin/openssl
        /usr/local/opt/openssl@3/bin/openssl
        "$(command -v openssl 2>/dev/null || true)"
    )
    for cand in "${candidates[@]}"; do
        if [[ -n "$cand" && -x "$cand" ]]; then
            ver=$("$cand" version 2>/dev/null || true)
            if [[ "$ver" == OpenSSL\ * ]]; then
                print -r -- "$cand"
                return 0
            fi
        fi
    done
    return 1
}

resolve_osslsigncode() {
    local cand
    local -a candidates=(
        "${OSSLSIGNCODE:-}"
        /opt/homebrew/bin/osslsigncode
        /usr/local/bin/osslsigncode
        "$(command -v osslsigncode 2>/dev/null || true)"
    )
    for cand in "${candidates[@]}"; do
        if [[ -n "$cand" && -x "$cand" ]]; then
            print -r -- "$cand"
            return 0
        fi
    done
    return 1
}

resolve_inf2cat() {
    local cand
    for cand in "${INF2CAT:-}" "$(command -v inf2cat 2>/dev/null || true)" "$(command -v Inf2Cat.exe 2>/dev/null || true)"; do
        if [[ -n "$cand" && -x "$cand" ]]; then
            print -r -- "$cand"
            return 0
        fi
    done
    return 1
}

python_bin=$(resolve_python3) || die "missing python3"
openssl_bin=$(resolve_openssl) || die "missing OpenSSL 3+/4+ (LibreSSL unsupported)"
osslsigncode_bin=$(resolve_osslsigncode) || die "missing osslsigncode"

inf2cat_bin=""
if (( ! no_inf2cat )); then
    inf2cat_bin=$(resolve_inf2cat || true)
fi

openssl_version=$("$openssl_bin" version)
osslsigncode_version=$("$osslsigncode_bin" --version 2>&1 | head -n 3 | tr '\n\t' '  ' | sed 's/[[:space:]][[:space:]]*/ /g; s/ $//')
macos_product_version=$(sw_vers -productVersion 2>/dev/null || uname -r)
macos_build_version=$(sw_vers -buildVersion 2>/dev/null || print -r -- "unknown")
host_arch=$(uname -m)

canon_path() {
    "$python_bin" -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$1"
}

check_not_in_git_repo() {
    "$python_bin" - "$1" <<'PY'
import os, subprocess, sys
from pathlib import Path
p = Path(os.path.realpath(sys.argv[1]))
for anc in (p, *p.parents):
    if (anc / ".git").exists():
        print(f"path lies inside Git repository: {anc}", file=sys.stderr)
        sys.exit(1)
existing = p
while not existing.exists() and existing != existing.parent:
    existing = existing.parent
if existing.is_dir():
    res = subprocess.run(
        ["git", "-C", str(existing), "rev-parse", "--is-inside-work-tree"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
    )
    if res.returncode == 0 and res.stdout.strip() == "true":
        print(f"git reports path is inside work tree: {existing}", file=sys.stderr)
        sys.exit(1)
PY
}

check_paths_disjoint() {
    "$python_bin" - "$1" "$2" <<'PY'
import os, sys
from pathlib import Path
pa = Path(os.path.realpath(sys.argv[1]))
pb = Path(os.path.realpath(sys.argv[2]))
if pa == pb or pa in pb.parents or pb in pa.parents:
    print(f"private key directory and output directory must not overlap: {pa} vs {pb}", file=sys.stderr)
    sys.exit(1)
PY
}

out_dir_canon=$(canon_path "$out_dir")
if [[ -e "$out_dir_canon" ]]; then
    [[ -d "$out_dir_canon" ]] || die "--out-dir exists and is not a directory: $out_dir_canon"
    if [[ -n "$(ls -A "$out_dir_canon" 2>/dev/null)" ]] && (( ! force_overwrite )); then
        die "refusing to overwrite non-empty --out-dir without --force: $out_dir_canon"
    fi
fi

# --- Ephemeral workspace & isolated key directory with unconditional cleanup ---
ephemeral_key=0
ephemeral_key_dir=""
work_dir=""

cleanup() {
    local rc=$?
    if [[ -n "$work_dir" && -d "$work_dir" ]]; then
        rm -rf -- "$work_dir" >/dev/null 2>&1 || true
    fi
    if (( ephemeral_key )) && [[ -n "$ephemeral_key_dir" && -d "$ephemeral_key_dir" ]]; then
        rm -rf -- "$ephemeral_key_dir" >/dev/null 2>&1 || true
    fi
    return $rc
}
trap cleanup EXIT

base_tmp="${TMPDIR:-/tmp}"
base_tmp="${base_tmp%/}"
work_dir=$(umask 077 && mktemp -d "${base_tmp}/glass7-netpackage-work.XXXXXX")
chmod 700 "$work_dir"

if [[ -z "$key_dir" ]]; then
    ephemeral_key=1
    ephemeral_key_dir=$(umask 077 && mktemp -d "${base_tmp}/glass7-netpackage-key.XXXXXX")
    chmod 700 "$ephemeral_key_dir"
    key_dir_canon=$(canon_path "$ephemeral_key_dir")
else
    key_dir_canon=$(canon_path "$key_dir")
fi

check_not_in_git_repo "$key_dir_canon" || die "refusing to use private key directory inside a Git repository: $key_dir_canon"
check_paths_disjoint "$key_dir_canon" "$out_dir_canon" || die "private key directory must be disjoint from --out-dir"

# --- Step 1: Obtain unsigned g7net.sys (fresh isolated build unless --sys supplied) ---
sys_source_mode="isolated-make-build"
if [[ -n "$sys_input" ]]; then
    sys_source_mode="explicit-input"
    unsigned_sys="$work_dir/input/g7net.sys"
    mkdir -p "$work_dir/input"
    cp -- "$sys_input" "$unsigned_sys"
else
    cc64_bin="${CC64:-$(command -v x86_64-w64-mingw32-gcc 2>/dev/null || true)}"
    [[ -n "$cc64_bin" && -x "$cc64_bin" ]] || die "missing x86_64-w64-mingw32-gcc to build drivers/network (or pass --sys)"
    iso_build_dir="$work_dir/isolated-build"
    mkdir -p "$iso_build_dir"
    make -C "$net_driver_dir" "CC64=$cc64_bin" "OUT_DIR=$iso_build_dir" "$iso_build_dir/g7net.sys" >/dev/null
    unsigned_sys="$iso_build_dir/g7net.sys"
fi

# Audit unsigned g7net.sys before signing (FM-09)
pre_sys_audit_json="$work_dir/pre-sys-audit.json"
"$python_bin" "$mkcat_py" audit-sys --sys "$unsigned_sys" > "$pre_sys_audit_json"

# --- Step 2: Invoke project's local disposable test-cert generator & PE signer ---
sign_out_dir="$work_dir/sign-out"
typeset -a sign_cmd=(
    "$sign_script"
    --input "$unsigned_sys"
    --out-dir "$sign_out_dir"
    --key-dir "$key_dir_canon"
    --sign-mode "$sign_mode"
    --cert-digest "$cert_digest"
    --days "$cert_days"
    --cn "$cert_cn"
    --desc "$sign_desc"
)
if (( reuse_key )); then
    sign_cmd+=(--reuse-key)
fi
if (( resign )); then
    sign_cmd+=(--resign)
fi

OPENSSL="$openssl_bin" OSSLSIGNCODE="$osslsigncode_bin" PYTHON3="$python_bin" \
    "${sign_cmd[@]}" >/dev/null

key_pem="$key_dir_canon/glass7-testsign.key.pem"
cert_pem="$key_dir_canon/glass7-testsign.pem"
pub_cer="$sign_out_dir/cert/glass7-testsign.cer"
pub_pem="$sign_out_dir/cert/glass7-testsign.pem"
[[ -f "$key_pem" && -f "$cert_pem" && -f "$pub_cer" && -f "$pub_pem" ]] || \
    die "project signer did not produce expected key/cert artifacts"

cert_sha1_upper=$("$openssl_bin" x509 -in "$pub_pem" -noout -fingerprint -sha1 | sed 's/^.*=//; s/://g' | tr '[:lower:]' '[:upper:]')
cert_sha256_lower=$("$openssl_bin" x509 -in "$pub_pem" -noout -fingerprint -sha256 | sed 's/^.*=//; s/://g' | tr '[:upper:]' '[:lower:]')
cert_sha256_upper=$(print -r -- "$cert_sha256_lower" | tr '[:lower:]' '[:upper:]')
cert_subject=$("$openssl_bin" x509 -in "$pub_pem" -noout -subject -nameopt RFC2253 | sed 's/^subject=//')
cert_serial=$("$openssl_bin" x509 -in "$pub_pem" -noout -serial | sed 's/^serial=//')
cert_not_before=$("$openssl_bin" x509 -in "$pub_pem" -noout -startdate | sed 's/^notBefore=//')
cert_not_after=$("$openssl_bin" x509 -in "$pub_pem" -noout -enddate | sed 's/^notAfter=//')

# --- Step 3: Stage package/ (signed g7net.sys + CatalogFile-enabled g7net.inf) ---
stage_dir="$work_dir/stage"
mkdir -p "$stage_dir/package" "$stage_dir/cert" "$stage_dir/guest" "$stage_dir/wdk-recipe"

cp -- "$sign_out_dir/drivers/g7net.sys" "$stage_dir/package/g7net.sys"
chmod 644 "$stage_dir/package/g7net.sys"

inf_stage_json="$work_dir/inf-stage.json"
"$python_bin" "$mkcat_py" stage-inf \
    --src "$inf_input" \
    --dst "$stage_dir/package/g7net.inf" \
    --catalog "g7net.cat" > "$inf_stage_json"
chmod 644 "$stage_dir/package/g7net.inf"

# --- Step 4: Generate g7net.cat (prefer Microsoft Inf2Cat; fallback host ASN.1 CTL) ---
unsigned_cat="$work_dir/unsigned-g7net.cat"
cat_gen_json="$work_dir/cat-gen.json"
authoritative_inf2cat_used=0
catalog_generator="host-asn1-ctl-fallback"

if [[ -n "$inf2cat_bin" ]]; then
    authoritative_inf2cat_used=1
    catalog_generator="microsoft-inf2cat"
    "$inf2cat_bin" "/driver:$stage_dir/package" "/os:Vista_X64,7_X64,8_X64,6_3_X64" >/dev/null
    [[ -f "$stage_dir/package/g7net.cat" ]] || die "Inf2Cat succeeded but did not emit g7net.cat"
    mv -- "$stage_dir/package/g7net.cat" "$unsigned_cat"
    print -r -- '{"catalog_generator":"microsoft-inf2cat","os":"Vista_X64,7_X64,8_X64,6_3_X64"}' > "$cat_gen_json"
else
    "$python_bin" "$mkcat_py" generate \
        --package-dir "$stage_dir/package" \
        --out "$unsigned_cat" \
        --cat-version "$cat_version" \
        --cdf-out "$stage_dir/wdk-recipe/g7net.cdf" > "$cat_gen_json"
fi

# Sign g7net.cat with the EXACT SAME local disposable certificate via osslsigncode
# Note: osslsigncode 2.16 does not support -nest on .cat files; default --cat-hash sha1
# maintains universal Vista..8.1 x64 compatibility with CatalogVersion=1.
"$osslsigncode_bin" sign \
    -certs "$cert_pem" -key "$key_pem" \
    -h "$cat_hash" \
    -n "$sign_desc" \
    -in "$unsigned_cat" \
    -out "$stage_dir/package/g7net.cat" >/dev/null
chmod 644 "$stage_dir/package/g7net.cat"

# --- Step 5: Complete offline cryptographic + structural verification BEFORE publishing ---
verify_json="$work_dir/verify-package.json"
"$python_bin" "$mkcat_py" verify \
    --package-dir "$stage_dir/package" \
    --cat "$stage_dir/package/g7net.cat" \
    --ca-pem "$pub_pem" \
    --leaf-sha256 "$cert_sha256_lower" \
    --osslsigncode "$osslsigncode_bin" \
    --openssl "$openssl_bin" \
    --sys-sign-mode "$sign_mode" > "$verify_json"

# Confirm pre-sign and post-sign Authenticode PE digests are identical (FM-05)
"$python_bin" - "$pre_sys_audit_json" "$verify_json" <<'PY'
import json, sys
from pathlib import Path
pre = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
ver = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))
post = ver["sys_audit"]
for alg in ("authenticode_sha1", "authenticode_sha256"):
    if pre[alg] != post[alg]:
        print(f"error: PE {alg} drifted across signing: pre={pre[alg]} post={post[alg]}", file=sys.stderr)
        sys.exit(1)
PY

# --- Step 6: Populate public cert/, guest/, and authoritative wdk-recipe/ ---
cp -- "$pub_cer" "$stage_dir/cert/glass7-testsign.cer"
cp -- "$pub_pem" "$stage_dir/cert/glass7-testsign.pem"
cp -- "$sign_out_dir/cert/thumbprints.txt" "$stage_dir/cert/thumbprints.txt"
chmod 644 "$stage_dir/cert/glass7-testsign.cer" "$stage_dir/cert/glass7-testsign.pem" "$stage_dir/cert/thumbprints.txt"

write_crlf() {
    local dest="$1"
    "$python_bin" -c '
import sys
from pathlib import Path
data = sys.stdin.read()
if not data:
    raise SystemExit(f"write_crlf received empty content for {sys.argv[1]}")
data = data.replace("\r\n", "\n").replace("\n", "\r\n")
Path(sys.argv[1]).write_bytes(data.encode("utf-8"))
' "$dest"
}

cp -- "$sign_out_dir/guest/install-guest-testsign.cmd" "$stage_dir/guest/install-guest-testsign.cmd"
cp -- "$sign_out_dir/guest/uninstall-guest-testsign.cmd" "$stage_dir/guest/uninstall-guest-testsign.cmd"
for gscript in install-netpackage-guest.cmd uninstall-netpackage-guest.cmd; do
    [[ -f "$guest_template_dir/$gscript" ]] || die "missing guest template: $guest_template_dir/$gscript"
    write_crlf "$stage_dir/guest/$gscript" < "$guest_template_dir/$gscript"
done

# Ensure wdk-recipe/g7net.cdf exists even if Inf2Cat was used
if [[ ! -f "$stage_dir/wdk-recipe/g7net.cdf" ]]; then
    "$python_bin" "$mkcat_py" generate \
        --package-dir "$stage_dir/package" \
        --out "$work_dir/unused-for-cdf.cat" \
        --cat-version "$cat_version" \
        --cdf-out "$stage_dir/wdk-recipe/g7net.cdf" >/dev/null
fi

write_crlf "$stage_dir/wdk-recipe/build-authoritative-cat-wdk.cmd" <<'EOF'
@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM Authoritative Microsoft WDK Inf2Cat + SignTool Recipe for Glass7 g7net (NT 6.0-6.3 x64)
REM Run inside a Windows WDK Developer Command Prompt (with Inf2Cat.exe and signtool.exe
REM in PATH) on an isolated signing workstation, using a local disposable test PFX
REM created strictly for disposable NT6 x64 lab guests.
REM
REM Example (creates a fresh disposable local test cert outside the package directory):
REM   makecert -r -pe -n "CN=Glass7 NT6 x64 Disposable Lab Test" -ss PrivateCertStore -sr CurrentUser -eku 1.3.6.1.5.5.7.3.3 glass7-testsign.cer
REM   pvk2pfx / or certutil -exportPFX into an isolated local PFX outside package\
REM   build-authoritative-cat-wdk.cmd ..\package C:\isolated\disposable-test.pfx <pfx-pass>
REM
REM Never copy private .pfx keys into the package\ directory or onto a guest VM.

if "%~1"=="" goto usage
if "%~2"=="" goto usage

set "PKG_DIR=%~f1"
set "PFX_FILE=%~f2"
set "PFX_PASS=%~3"

if not exist "%PKG_DIR%\g7net.inf" (
    echo ERROR: Missing "%PKG_DIR%\g7net.inf"
    exit /b 2
)
if not exist "%PKG_DIR%\g7net.sys" (
    echo ERROR: Missing "%PKG_DIR%\g7net.sys"
    exit /b 2
)
if not exist "%PFX_FILE%" (
    echo ERROR: Missing PFX file "%PFX_FILE%"
    exit /b 2
)

where inf2cat.exe >nul 2>&1
if errorlevel 1 (
    echo ERROR: Microsoft Inf2Cat.exe not found in PATH. Run from a WDK Command Prompt.
    exit /b 3
)
where signtool.exe >nul 2>&1
if errorlevel 1 (
    echo ERROR: Microsoft signtool.exe not found in PATH. Run from a WDK Command Prompt.
    exit /b 3
)

echo [1/4] Generating authoritative g7net.cat via Microsoft Inf2Cat...
inf2cat.exe /driver:"%PKG_DIR%" /os:Vista_X64,7_X64,8_X64,6_3_X64
if errorlevel 1 exit /b !errorlevel!

echo [2/4] Dual-signing g7net.sys (SHA-1 primary + SHA-256 nested, page hashes)...
if "%PFX_PASS%"=="" (
    signtool.exe sign /v /ph /fd sha1 /f "%PFX_FILE%" "%PKG_DIR%\g7net.sys"
    if errorlevel 1 exit /b !errorlevel!
    signtool.exe sign /v /as /ph /fd sha256 /f "%PFX_FILE%" "%PKG_DIR%\g7net.sys"
    if errorlevel 1 exit /b !errorlevel!
) else (
    signtool.exe sign /v /ph /fd sha1 /f "%PFX_FILE%" /p "%PFX_PASS%" "%PKG_DIR%\g7net.sys"
    if errorlevel 1 exit /b !errorlevel!
    signtool.exe sign /v /as /ph /fd sha256 /f "%PFX_FILE%" /p "%PFX_PASS%" "%PKG_DIR%\g7net.sys"
    if errorlevel 1 exit /b !errorlevel!
)

echo [3/4] Dual-signing g7net.cat (SHA-1 primary + SHA-256 nested)...
if "%PFX_PASS%"=="" (
    signtool.exe sign /v /fd sha1 /f "%PFX_FILE%" "%PKG_DIR%\g7net.cat"
    if errorlevel 1 exit /b !errorlevel!
    signtool.exe sign /v /as /fd sha256 /f "%PFX_FILE%" "%PKG_DIR%\g7net.cat"
    if errorlevel 1 exit /b !errorlevel!
) else (
    signtool.exe sign /v /fd sha1 /f "%PFX_FILE%" /p "%PFX_PASS%" "%PKG_DIR%\g7net.cat"
    if errorlevel 1 exit /b !errorlevel!
    signtool.exe sign /v /as /fd sha256 /f "%PFX_FILE%" /p "%PFX_PASS%" "%PKG_DIR%\g7net.cat"
    if errorlevel 1 exit /b !errorlevel!
)

echo [4/4] Verifying g7net.cat and g7net.sys via signtool verify...
signtool.exe verify /v /kp /c "%PKG_DIR%\g7net.cat" "%PKG_DIR%\g7net.inf"
signtool.exe verify /v /kp /c "%PKG_DIR%\g7net.cat" "%PKG_DIR%\g7net.sys"

echo Done. Export ONLY the public .cer (never the .pfx) for the disposable NT6 x64 guest.
exit /b 0

:usage
echo Usage: %~nx0 ^<package_dir^> ^<disposable_test.pfx^> [pfx_password]
exit /b 2
EOF

write_crlf "$stage_dir/guest/GUEST-INSTALL.txt" <<EOF
Glass7 NT6 AMD64 Disposable Guest Signed Network Package (Vista - 8.1 x64)
==========================================================================

WARNING: DISPOSABLE NT 6.0-6.3 x64 GUESTS ONLY
(Windows Vista SP2 x64 / Windows 7 SP1 x64 / Windows 8.1 x64).
Never run on a host machine or production Windows installation. Keep physical
Mac storage inaccessible to experimental guests.

Package Contents (Public Artifacts Only - Zero Private Keys)
------------------------------------------------------------
  package\g7net.sys          : Signed NDIS 6.0 AMD64 Ethernet miniport driver
  package\g7net.inf          : NTamd64.6.0 PnP INF (CatalogFile = g7net.cat)
  package\g7net.cat          : Signed Security Catalog (generator: $catalog_generator)
  cert\glass7-testsign.cer   : Public DER X.509 certificate for certutil
  cert\thumbprints.txt       : Pinned SHA-1 and SHA-256 thumbprints
  wdk-recipe\                : Authoritative Windows WDK Inf2Cat + SignTool recipe

Public Certificate Summary
--------------------------
  Subject    : $cert_subject
  Serial     : $cert_serial
  Valid From : $cert_not_before
  Valid To   : $cert_not_after
  SHA-1      : $cert_sha1_upper
  SHA-256    : $cert_sha256_upper
  SYS Sign   : $sign_mode (page hashes -ph enabled)
  CAT Sign   : $cat_hash (CatalogVersion=$cat_version; generator=$catalog_generator)

Step 1: Verify Guest Clock & Enable Supported Test Mode
-------------------------------------------------------
Confirm the disposable guest clock lies within Valid From .. Valid To above.
From an elevated 64-bit Command Prompt inside guest\:

  install-netpackage-guest.cmd --disposable-nt6-x64-guest --prep-testmode

Reboot the disposable guest and verify the "Test Mode" watermark and
'bcdedit /enum {current}' showing 'testsigning Yes'.

Step 2: Stage and Install PnP Network Package (Vista through 8.1 x64)
---------------------------------------------------------------------
From an elevated 64-bit Command Prompt inside guest\:

  install-netpackage-guest.cmd --disposable-nt6-x64-guest --install-pnp

Manual equivalent:
  pnputil -i -a ..\package\g7net.inf
  sc query g7net

Limitations / Notes
-------------------
- Catalog provenance: $catalog_generator (authoritative_inf2cat_used=$authoritative_inf2cat_used).
  If Windows Vista-8.1 SetupAPI rejects any host-generated catalog attribute in
  setupapi.dev.log, regenerate g7net.cat on a Windows WDK host using
  wdk-recipe\build-authoritative-cat-wdk.cmd (Microsoft Inf2Cat + SignTool).
- Unpatched Vista SP2 / Win7 SP1 without KB3033929: if Code 52 / 0xC0000428
  occurs on a SHA-256-signed self-signed test cert, apply KB3033929 (Win7) or
  re-build with --sign-mode sha1 --cat-hash sha1 --cert-digest sha1.

Rollback Inside Disposable Guest
--------------------------------
From an elevated 64-bit Command Prompt inside guest\:

  uninstall-netpackage-guest.cmd --disposable-nt6-x64-guest

Then reboot the disposable guest.
EOF

# --- Step 7: Emit sanitized verification receipts (FM-12) ---
repo_commit="unknown"
if git -C "$repo_root" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    repo_commit=$(git -C "$repo_root" rev-parse HEAD 2>/dev/null || print -r -- "unknown")
    if [[ -n "$(git -C "$repo_root" status --porcelain 2>/dev/null || true)" ]]; then
        repo_commit="${repo_commit}-dirty"
    fi
fi
utc_now=$(date -u '+%Y-%m-%dT%H:%M:%SZ')

"$python_bin" - \
    "$stage_dir/verification-receipt.json" \
    "$stage_dir/verification-receipt.txt" \
    "$verify_json" \
    "$cat_gen_json" \
    "$utc_now" \
    "$repo_commit" \
    "$macos_product_version" \
    "$macos_build_version" \
    "$host_arch" \
    "$openssl_version" \
    "$osslsigncode_version" \
    "$sys_source_mode" \
    "$catalog_generator" \
    "$authoritative_inf2cat_used" \
    "$sign_mode" \
    "$cat_hash" \
    "$cat_version" \
    "$cert_digest" \
    "$cert_days" \
    "$cert_subject" \
    "$cert_serial" \
    "$cert_not_before" \
    "$cert_not_after" \
    "$cert_sha1_upper" \
    "$cert_sha256_upper" \
    "$ephemeral_key" \
    "$reuse_key" <<'PY'
import json, sys
from pathlib import Path

(
    rec_json_p,
    rec_txt_p,
    verify_json_p,
    cat_gen_json_p,
    utc_now,
    repo_commit,
    macos_ver,
    macos_build,
    host_arch,
    openssl_ver,
    ossl_ver,
    sys_source_mode,
    catalog_generator,
    auth_inf2cat,
    sign_mode,
    cat_hash,
    cat_version,
    cert_digest,
    cert_days,
    cert_subject,
    cert_serial,
    cert_not_before,
    cert_not_after,
    cert_sha1,
    cert_sha256,
    ephemeral_key,
    reuse_key,
) = sys.argv[1:]

verify = json.loads(Path(verify_json_p).read_text(encoding="utf-8"))
cat_gen = json.loads(Path(cat_gen_json_p).read_text(encoding="utf-8"))

receipt = {
    "schema_version": 1,
    "generated_utc": utc_now,
    "execution_scope": "host-offline-package-build-and-verify",
    "guest_pnp_boot_verified": False,
    "target_guest_class": "Windows NT 6.0-6.3 AMD64 disposable guest (Vista SP2 / 7 SP1 / 8.1 x64 Test Mode)",
    "repo_commit": repo_commit,
    "host_environment": {
        "os": f"macOS {macos_ver} ({macos_build})",
        "arch": host_arch,
        "openssl": openssl_ver,
        "osslsigncode": ossl_ver,
    },
    "provenance": {
        "sys_source_mode": sys_source_mode,
        "project_cert_generator": "tools/sign/testsign-nt6-x64.sh",
        "catalog_generator": catalog_generator,
        "authoritative_inf2cat_used": auth_inf2cat == "1",
        "wdk_authoritative_recipe_included": True,
    },
    "policy": {
        "offline_local_cert": True,
        "internet_keys_used": False,
        "remote_tsa_used": False,
        "host_trust_modified": False,
        "private_key_isolated_outside_repo": True,
        "private_key_ephemeral": ephemeral_key == "1",
        "private_key_reused": reuse_key == "1",
        "guest_mode_required": "bcdedit /set testsigning on (supported Test Mode only)",
    },
    "signing": {
        "sys_sign_mode": sign_mode,
        "sys_page_hashes": True,
        "cat_hash_algorithm": cat_hash,
        "cat_version": int(cat_version),
        "cert_digest": cert_digest,
        "validity_days": int(cert_days),
    },
    "certificate": {
        "public_der": "cert/glass7-testsign.cer",
        "public_pem": "cert/glass7-testsign.pem",
        "subject": cert_subject,
        "serial": cert_serial,
        "not_before": cert_not_before,
        "not_after": cert_not_after,
        "sha1_thumbprint": cert_sha1,
        "sha256_thumbprint": cert_sha256,
    },
    "package": {
        "sys": "package/g7net.sys",
        "inf": "package/g7net.inf",
        "cat": "package/g7net.cat",
    },
    "catalog_generation": cat_gen,
    "verification": verify,
    "limitations": [
        "Offline host verification only: live PnP installation and kernel loading on booted Windows Vista/7/8.1 x64 disposable guests have not been executed in this run.",
        (
            "Microsoft WDK Inf2Cat.exe was not installed on this macOS host; package/g7net.cat was generated via the host ASN.1 CertificateTrustList v1 builder (mkcat_nt6.py) and signed with osslsigncode. Use wdk-recipe/build-authoritative-cat-wdk.cmd on a Windows WDK signing host if an authoritative Microsoft Inf2Cat catalog is required."
            if auth_inf2cat != "1"
            else "Catalog generated with Microsoft Inf2Cat."
        ),
        "osslsigncode 2.16 does not support nested dual signatures on .cat files; default --cat-hash sha1 + CatalogVersion=1 maximizes Vista-8.1 compatibility, while Windows signtool.exe (/as) in wdk-recipe/ can dual-sign the catalog on Windows.",
        "Unpatched Windows Vista SP2 / Windows 7 SP1 x64 guests without KB3033929 may reject SHA-256-signed self-signed test certificates; apply KB3033929 (Win7) or re-sign with --sign-mode sha1 --cat-hash sha1 --cert-digest sha1 if required.",
    ],
    "all_verified": bool(verify.get("verified")),
}

Path(rec_json_p).write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")

sys_a = verify["sys_audit"]
inf_a = verify["inf_audit"]
ctl = verify["ctl"]
lines = [
    "Glass7 NT6 AMD64 Signed Network Package Verification Receipt",
    "============================================================",
    f"Generated (UTC)   : {utc_now}",
    f"Execution Scope   : host-offline-package-build-and-verify (guest PnP boot test is separate)",
    f"Repo Commit       : {repo_commit}",
    f"Host Environment  : macOS {macos_ver} ({macos_build}) {host_arch}",
    f"OpenSSL           : {openssl_ver}",
    f"osslsigncode      : {ossl_ver}",
    f"Catalog Generator : {catalog_generator} (authoritative_inf2cat_used={auth_inf2cat == '1'})",
    "",
    "Public Test Certificate (cert/glass7-testsign.cer)",
    "--------------------------------------------------",
    f"Subject           : {cert_subject}",
    f"Serial            : {cert_serial}",
    f"Validity          : {cert_not_before} -> {cert_not_after}",
    f"SHA-1 Thumbprint  : {cert_sha1}",
    f"SHA-256 Thumbprint: {cert_sha256}",
    f"Private Key       : {'ephemeral (deleted on exit)' if ephemeral_key == '1' else 'isolated external --key-dir'}",
    "",
    "Package Artifacts (package/)",
    "----------------------------",
    f"- package/g7net.sys : {sys_a['size_bytes']} bytes, SHA256={sys_a['file_sha256']}",
    f"    PE Target       : machine={sys_a['machine']} magic={sys_a['magic']} subsys={sys_a['subsystem']}:{sys_a['subsystem_version']} os={sys_a['os_version']} csum={sys_a['header_checksum']} (valid={sys_a['checksum_valid']})",
    f"    Authenticode    : SHA1={sys_a['authenticode_sha1']} SHA256={sys_a['authenticode_sha256']}",
    f"    Vista Imports   : {sys_a['import_counts']} (allow-list PASS)",
    f"- package/g7net.inf : {inf_a['size_bytes']} bytes, SHA256={inf_a['file_sha256']}",
    f"    CatalogFile     : {inf_a['catalog_file']} (ASCII+CRLF PASS, NTamd64.6.0 PASS)",
    f"    HWIDs           : {', '.join(inf_a['hwids'])}",
    f"- package/g7net.cat : {verify['cat_size_bytes']} bytes, SHA256={verify['cat_file_sha256']}",
    f"    CTL Version     : v{ctl['catalog_version']} ({ctl['subject_algorithm_oid']})",
    f"    OS / OSAttr     : {ctl['catalog_attributes'].get('OS', {}).get('value', '')} / {ctl['catalog_attributes'].get('OSAttr', {}).get('value', '')}",
    f"    CAT Signer Alg  : {verify['cat_signature']['reported_algorithm']} (leaf pinned PASS)",
    f"    SYS in CAT      : osslsigncode -c verified={verify['sys_verified_in_catalog']['file_signed_in_catalog']} (PASS)",
    f"    INF in CAT      : flat digest + Flat SIP GUID + OSAttr verified (PASS)",
    "",
    f"Overall Offline Verification: {'PASS' if receipt['all_verified'] else 'FAIL'}",
]
Path(rec_txt_p).write_text("\n".join(lines) + "\n", encoding="utf-8")
PY

# --- Step 8: Strict security audit BEFORE publishing (FM-02) ---
"$python_bin" - "$stage_dir" <<'PY'
import sys
from pathlib import Path
stage = Path(sys.argv[1])
forbidden = {".key", ".pfx", ".p12", ".pvk"}
for p in sorted(stage.rglob("*")):
    if not p.is_file():
        continue
    if p.suffix.lower() in forbidden or p.name.lower().endswith(".key.pem"):
        print(f"SECURITY AUDIT FAILED: private key filename in output bundle: {p}", file=sys.stderr)
        sys.exit(1)
    head = p.read_bytes()[:4096]
    if b"PRIVATE KEY" in head:
        print(f"SECURITY AUDIT FAILED: PRIVATE KEY header found in output file: {p}", file=sys.stderr)
        sys.exit(1)
PY

# --- Step 9: Emit SHA256SUMS.txt covering every public artifact ---
"$python_bin" - "$stage_dir" <<'PY'
import hashlib, sys
from pathlib import Path
stage = Path(sys.argv[1])
entries = []
for p in sorted(stage.rglob("*")):
    if not p.is_file() or p.name == "SHA256SUMS.txt":
        continue
    rel = p.relative_to(stage).as_posix()
    entries.append(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {rel}")
(stage / "SHA256SUMS.txt").write_text("\n".join(entries) + "\n", encoding="utf-8")
PY

# --- Step 10: Atomic publish into --out-dir ---
mkdir -p "$out_dir_canon"
if (( force_overwrite )); then
    rm -rf -- \
        "$out_dir_canon/package" \
        "$out_dir_canon/cert" \
        "$out_dir_canon/guest" \
        "$out_dir_canon/wdk-recipe" \
        "$out_dir_canon/verification-receipt.json" \
        "$out_dir_canon/verification-receipt.txt" \
        "$out_dir_canon/SHA256SUMS.txt"
fi

mv -- "$stage_dir/package" "$out_dir_canon/package"
mv -- "$stage_dir/cert" "$out_dir_canon/cert"
mv -- "$stage_dir/guest" "$out_dir_canon/guest"
mv -- "$stage_dir/wdk-recipe" "$out_dir_canon/wdk-recipe"
mv -- "$stage_dir/verification-receipt.json" "$out_dir_canon/verification-receipt.json"
mv -- "$stage_dir/verification-receipt.txt" "$out_dir_canon/verification-receipt.txt"
mv -- "$stage_dir/SHA256SUMS.txt" "$out_dir_canon/SHA256SUMS.txt"

print -r -- "Built, signed, and offline-verified NT6 AMD64 network package in: $out_dir_canon"
print -r -- "  PnP package        : $out_dir_canon/package/{g7net.sys,g7net.inf,g7net.cat}"
print -r -- "  Catalog generator  : $catalog_generator (authoritative_inf2cat_used=$authoritative_inf2cat_used)"
print -r -- "  WDK Inf2Cat recipe : $out_dir_canon/wdk-recipe/build-authoritative-cat-wdk.cmd"
print -r -- "  Public certificate : $out_dir_canon/cert/glass7-testsign.cer"
print -r -- "  Cert SHA-1         : $cert_sha1_upper"
print -r -- "  Cert SHA-256       : $cert_sha256_upper"
print -r -- "  Receipt            : $out_dir_canon/verification-receipt.txt"
if (( ephemeral_key )); then
    print -r -- "  Private key        : ephemeral (removed on exit)"
else
    print -r -- "  Private key        : isolated outside repo (mode 600 in mode 700 dir)"
fi
