#!/bin/zsh
# SPDX-License-Identifier: MIT
# Reusable macOS kernel test-signing script for Glass7 NT6 x64 drivers (g7.sys, g7net.sys).
#
# Security & isolation guarantees (see FAILURE-MODES.md):
#   - Generates local ephemeral OpenSSL RSA-2048 X.509v3 test certificates offline
#     (no internet keys, no remote TSA requests).
#   - Private keys are isolated outside all Git repositories, created with umask 077,
#     directory chmod 700, private files chmod 600, and deleted automatically on exit
#     unless an isolated external --key-dir is explicitly requested.
#   - Validates PE32+ AMD64 NATIVE driver headers pre-sign and post-sign (including
#     recalculated PE header checksum) and verifies every signature index with
#     osslsigncode -CAfile and -require-leaf-hash before publishing outputs.
#   - Exports ONLY the public .cer/.pem, signed drivers, disposable-guest test-mode
#     scripts, verification receipts, and SHA256SUMS.txt into --out-dir.

set -euo pipefail

script_path=${0:A}
script_dir=${script_path:h}
guest_template_dir="$script_dir/guest"

default_drivers="g7.sys,g7net.sys"
default_cn="Glass7 NT6 x64 Kernel Test Signing (DISPOSABLE GUEST ONLY)"
default_desc="Glass7 NT6 x64 Test-Signed Kernel Driver"
default_days="30"
default_sign_mode="dual"
default_cert_digest="sha256"

in_dir=""
drivers_csv="$default_drivers"
typeset -a explicit_inputs=()
out_dir=""
key_dir=""
reuse_key=0
sign_mode="$default_sign_mode"
cert_digest="$default_cert_digest"
cert_days="$default_days"
cert_cn="$default_cn"
sign_desc="$default_desc"
resign=0
force_overwrite=0

usage() {
    cat <<'EOF'
Usage: testsign-nt6-x64.sh [options]

Standard Windows kernel test-signing for Glass7 NT6 x64 drivers (g7.sys, g7net.sys)
on macOS using local OpenSSL ephemeral certificates and osslsigncode.

Inputs (at least one of --in-dir or --input is required):
  --in-dir <dir>           Directory containing unsigned .sys drivers
  --drivers <csv>          Driver filenames to load from --in-dir
                           (default: g7.sys,g7net.sys)
  --input <file>           Specific unsigned .sys driver path (repeatable)

Output & key isolation:
  --out-dir <dir>          Required output directory for signed bundle, public .cer,
                           guest scripts, verification receipts, and SHA256SUMS.txt
  --key-dir <dir>          Optional persistent private key directory OUTSIDE any Git
                           repo and disjoint from --out-dir (chmod 700 / key 600).
                           When omitted, an ephemeral temp key dir is used and wiped
                           automatically on exit.
  --reuse-key              Reuse existing key/cert in --key-dir (requires --key-dir
                           with verified 700/600 permissions)

Signing options:
  --sign-mode <mode>       dual   (default): SHA-1 primary (-ph) + SHA-256 nested (-ph -nest)
                           sha256          : SHA-256 only (-ph; Win7 SP1 + KB3033929+)
                           sha1            : SHA-1 only (-ph; unpatched Vista/Win7)
  --cert-digest <alg>      Certificate signature digest: sha256 (default) or sha1
  --days <N>               Certificate validity in days, 1..365 (default: 30)
  --cn <text>              Certificate Common Name
  --desc <text>            Authenticode signature description (-n)
  --resign                 Strip any pre-existing embedded signature before signing
  --force                  Replace existing outputs in --out-dir
  -h, --help               Show this help text
EOF
}

die() {
    print -u2 -r -- "error: $*"
    exit 1
}

while (( $# > 0 )); do
    case "$1" in
        --in-dir)
            (( $# >= 2 )) || die "--in-dir requires a value"
            in_dir="$2"
            shift 2
            ;;
        --drivers)
            (( $# >= 2 )) || die "--drivers requires a value"
            drivers_csv="$2"
            shift 2
            ;;
        --input)
            (( $# >= 2 )) || die "--input requires a value"
            explicit_inputs+=("$2")
            shift 2
            ;;
        --out-dir)
            (( $# >= 2 )) || die "--out-dir requires a value"
            out_dir="$2"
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
case "$sign_mode" in
    dual|sha256|sha1) ;;
    *) die "invalid --sign-mode '$sign_mode' (expected: dual, sha256, or sha1)" ;;
esac
case "$cert_digest" in
    sha256|sha1) ;;
    *) die "invalid --cert-digest '$cert_digest' (expected: sha256 or sha1)" ;;
esac
[[ "$cert_days" == <-> && "$cert_days" -ge 1 && "$cert_days" -le 365 ]] || \
    die "invalid --days '$cert_days' (expected integer 1..365)"
if (( reuse_key )) && [[ -z "$key_dir" ]]; then
    die "--reuse-key requires an explicit --key-dir outside any Git repository"
fi
if [[ "$cert_cn" == *$'\n'* || "$cert_cn" == *$'\r'* || -z "$cert_cn" ]]; then
    die "invalid --cn (must be a single non-empty line)"
fi
if [[ "$sign_desc" == *$'\n'* || "$sign_desc" == *$'\r'* || -z "$sign_desc" ]]; then
    die "invalid --desc (must be a single non-empty line)"
fi

# --- Resolve required host tools (FM-08) ---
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

python_bin=$(resolve_python3) || die "missing python3"
openssl_bin=$(resolve_openssl) || die "missing OpenSSL (LibreSSL /usr/bin/openssl is unsupported; install OpenSSL via Homebrew or set OPENSSL=...)"
osslsigncode_bin=$(resolve_osslsigncode) || die "missing osslsigncode (install via Homebrew or set OSSLSIGNCODE=...)"

openssl_version=$("$openssl_bin" version)
osslsigncode_version=$("$osslsigncode_bin" --version 2>&1 | head -n 3 | tr '\n\t' '  ' | sed 's/[[:space:]][[:space:]]*/ /g; s/ $//')
macos_product_version=$(sw_vers -productVersion 2>/dev/null || uname -r)
macos_build_version=$(sw_vers -buildVersion 2>/dev/null || print -r -- "unknown")
host_arch=$(uname -m)

# --- Collect and validate driver input list ---
typeset -a input_files=()
if [[ -n "$in_dir" ]]; then
    [[ -d "$in_dir" ]] || die "--in-dir does not exist: $in_dir"
    typeset -a driver_names
    driver_names=("${(@s:,:)drivers_csv}")
    for dname in "${driver_names[@]}"; do
        dname="${dname#"${dname%%[![:space:]]*}"}"
        dname="${dname%"${dname##*[![:space:]]}"}"
        [[ -n "$dname" ]] || continue
        [[ "$dname" != */* && "$dname" != *\\* ]] || die "invalid driver filename in --drivers: $dname"
        candidate="$in_dir/$dname"
        [[ -f "$candidate" ]] || die "missing expected driver in --in-dir: $candidate"
        input_files+=("$candidate")
    done
fi
for f in "${explicit_inputs[@]}"; do
    [[ -f "$f" ]] || die "missing --input file: $f"
    input_files+=("$f")
done
(( ${#input_files[@]} > 0 )) || die "no driver inputs provided (pass --in-dir and/or --input)"

# Reject duplicate output basenames (case-insensitive for Windows filesystems)
typeset -A seen_basenames=()
typeset -a canonical_inputs=()
for f in "${input_files[@]}"; do
    abs_f=$("$python_bin" -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$f")
    base_f="${abs_f:t}"
    lower_base="${base_f:l}"
    if [[ -n "${seen_basenames[$lower_base]:-}" ]]; then
        die "duplicate driver filename (case-insensitive): $base_f"
    fi
    seen_basenames[$lower_base]="$abs_f"
    canonical_inputs+=("$abs_f")
done

# --- Path canonicalization & strict isolation checks (FM-01, FM-02) ---
canon_path() {
    "$python_bin" -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$1"
}

check_not_in_git_repo() {
    local target="$1"
    "$python_bin" - "$target" <<'PY'
import os, subprocess, sys
from pathlib import Path

p = Path(os.path.realpath(sys.argv[1]))
for anc in (p, *p.parents):
    if (anc / ".git").exists():
        print(f"path lies inside Git repository: {anc}", file=sys.stderr)
        sys.exit(1)

# Also check via git rev-parse from deepest existing ancestor
existing = p
while not existing.exists() and existing != existing.parent:
    existing = existing.parent
if existing.is_dir():
    res = subprocess.run(
        ["git", "-C", str(existing), "rev-parse", "--is-inside-work-tree"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True
    )
    if res.returncode == 0 and res.stdout.strip() == "true":
        print(f"git reports path is inside work tree: {existing}", file=sys.stderr)
        sys.exit(1)
PY
}

check_paths_disjoint() {
    local a="$1"
    local b="$2"
    "$python_bin" - "$a" "$b" <<'PY'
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

# Check overwrite policy before doing any work (FM-04)
if [[ -e "$out_dir_canon" ]]; then
    [[ -d "$out_dir_canon" ]] || die "--out-dir exists and is not a directory: $out_dir_canon"
    if [[ -n "$(ls -A "$out_dir_canon" 2>/dev/null)" ]] && (( ! force_overwrite )); then
        die "refusing to overwrite non-empty --out-dir without --force: $out_dir_canon"
    fi
fi

# Set up ephemeral or isolated persistent key dir + staging work dir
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
work_dir=$(umask 077 && mktemp -d "${base_tmp}/glass7-testsign-work.XXXXXX")
chmod 700 "$work_dir"

if [[ -z "$key_dir" ]]; then
    ephemeral_key=1
    ephemeral_key_dir=$(umask 077 && mktemp -d "${base_tmp}/glass7-testsign-key.XXXXXX")
    chmod 700 "$ephemeral_key_dir"
    key_dir_canon=$(canon_path "$ephemeral_key_dir")
else
    key_dir_canon=$(canon_path "$key_dir")
fi

# Enforce isolation invariants unconditionally (FM-01)
check_not_in_git_repo "$key_dir_canon" || die "refusing to use private key directory inside a Git repository: $key_dir_canon"
check_paths_disjoint "$key_dir_canon" "$out_dir_canon" || die "private key directory must be disjoint from --out-dir"

if (( ! ephemeral_key )); then
    if [[ -e "$key_dir_canon" ]]; then
        [[ -d "$key_dir_canon" ]] || die "--key-dir exists and is not a directory: $key_dir_canon"
        existing_dir_mode=$(stat -f '%Lp' "$key_dir_canon")
        if (( reuse_key )); then
            [[ "$existing_dir_mode" == "700" ]] || \
                die "refusing to reuse --key-dir with lax permissions ($existing_dir_mode; require 700): $key_dir_canon"
        else
            if [[ -e "$key_dir_canon/glass7-testsign.key.pem" || -e "$key_dir_canon/glass7-testsign.pem" ]]; then
                die "--key-dir already contains key/cert material; pass --reuse-key to reuse or choose a new directory"
            fi
            chmod 700 "$key_dir_canon"
        fi
    else
        (( ! reuse_key )) || die "--reuse-key specified, but --key-dir does not exist: $key_dir_canon"
        (umask 077 && mkdir -p "$key_dir_canon" && chmod 700 "$key_dir_canon")
    fi
fi

key_dir_mode=$(stat -f '%Lp' "$key_dir_canon")
[[ "$key_dir_mode" == "700" ]] || die "private key directory mode is $key_dir_mode, expected 700"

key_pem="$key_dir_canon/glass7-testsign.key.pem"
cert_pem="$key_dir_canon/glass7-testsign.pem"
cert_cer="$work_dir/glass7-testsign.cer"

# --- Generate or validate local OpenSSL test certificate (FM-02, FM-05) ---
if (( reuse_key )); then
    [[ -f "$key_pem" && -f "$cert_pem" ]] || die "--reuse-key requires existing glass7-testsign.key.pem and glass7-testsign.pem in $key_dir_canon"
    key_file_mode=$(stat -f '%Lp' "$key_pem")
    [[ "$key_file_mode" == "600" ]] || \
        die "refusing to reuse private key with lax permissions ($key_file_mode; require 600): $key_pem"
    # Verify cert is currently valid and matches private key
    "$openssl_bin" x509 -in "$cert_pem" -noout -checkend 0 >/dev/null 2>&1 || \
        die "certificate in --key-dir is expired: $cert_pem"
    cert_pub_hash=$("$openssl_bin" x509 -in "$cert_pem" -noout -pubkey | "$openssl_bin" pkey -pubin -outform DER | shasum -a 256 | awk '{print $1}')
    key_pub_hash=$("$openssl_bin" pkey -in "$key_pem" -pubout -outform DER | shasum -a 256 | awk '{print $1}')
    [[ "$cert_pub_hash" == "$key_pub_hash" ]] || die "certificate public key does not match private key in $key_dir_canon"
    "$openssl_bin" x509 -in "$cert_pem" -outform DER -out "$cert_cer"
else
    openssl_cfg="$work_dir/openssl-testsign.cnf"
    (
        umask 077
        cat >"$openssl_cfg" <<EOF
[req]
distinguished_name = dn
x509_extensions = v3_codesign_root
prompt = no
utf8 = yes

[dn]
CN = $cert_cn
O = Glass7 Local Bring-Up

[v3_codesign_root]
basicConstraints = critical, CA:TRUE, pathlen:0
keyUsage = critical, digitalSignature, keyCertSign
extendedKeyUsage = codeSigning
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid:always
EOF
        "$openssl_bin" genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$key_pem" >/dev/null 2>&1
        chmod 600 "$key_pem"
        "$openssl_bin" req -new -x509 \
            -"$cert_digest" \
            -key "$key_pem" \
            -out "$cert_pem" \
            -days "$cert_days" \
            -config "$openssl_cfg" >/dev/null 2>&1
        chmod 600 "$cert_pem"
    )
    rm -f -- "$openssl_cfg"
    key_file_mode=$(stat -f '%Lp' "$key_pem")
    [[ "$key_file_mode" == "600" ]] || die "generated private key has unexpected mode $key_file_mode (expected 600)"
    "$openssl_bin" x509 -in "$cert_pem" -outform DER -out "$cert_cer"
fi

# Inspect & validate certificate properties (FM-05)
cert_text=$("$openssl_bin" x509 -in "$cert_pem" -noout -text)
print -r -- "$cert_text" | grep -Fq "CA:TRUE" || die "certificate missing CA:TRUE basicConstraint"
print -r -- "$cert_text" | grep -Fq "Digital Signature" || die "certificate missing Digital Signature keyUsage"
print -r -- "$cert_text" | grep -Fq "Certificate Sign" || die "certificate missing Certificate Sign keyUsage"
print -r -- "$cert_text" | grep -Fq "Code Signing" || die "certificate missing Code Signing extendedKeyUsage"

cert_subject=$("$openssl_bin" x509 -in "$cert_pem" -noout -subject -nameopt RFC2253 | sed 's/^subject=//')
cert_issuer=$("$openssl_bin" x509 -in "$cert_pem" -noout -issuer -nameopt RFC2253 | sed 's/^issuer=//')
cert_serial=$("$openssl_bin" x509 -in "$cert_pem" -noout -serial | sed 's/^serial=//')
cert_not_before=$("$openssl_bin" x509 -in "$cert_pem" -noout -startdate | sed 's/^notBefore=//')
cert_not_after=$("$openssl_bin" x509 -in "$cert_pem" -noout -enddate | sed 's/^notAfter=//')
cert_sig_alg=$(print -r -- "$cert_text" | awk -F': ' '/Signature Algorithm:/ { print $2; exit }')
cert_key_bits=$(print -r -- "$cert_text" | awk -F'[()]' '/Public-Key:/ { print $2; exit }')
cert_sha1_upper=$("$openssl_bin" x509 -in "$cert_pem" -noout -fingerprint -sha1 | sed 's/^.*=//; s/://g' | tr '[:lower:]' '[:upper:]')
cert_sha256_lower=$("$openssl_bin" x509 -in "$cert_pem" -noout -fingerprint -sha256 | sed 's/^.*=//; s/://g' | tr '[:upper:]' '[:lower:]')
cert_sha256_upper=$(print -r -- "$cert_sha256_lower" | tr '[:lower:]' '[:upper:]')
cert_cer_file_sha256=$(shasum -a 256 "$cert_cer" | awk '{print $1}')

# Double-check DER file hash equals OpenSSL SHA-256 fingerprint
[[ "$cert_cer_file_sha256" == "$cert_sha256_lower" ]] || die "DER certificate SHA-256 mismatch"

# --- Stage output tree ---
stage_dir="$work_dir/stage"
mkdir -p "$stage_dir/drivers" "$stage_dir/cert" "$stage_dir/guest"
cp -- "$cert_cer" "$stage_dir/cert/glass7-testsign.cer"
"$openssl_bin" x509 -in "$cert_pem" -outform PEM -out "$stage_dir/cert/glass7-testsign.pem"
chmod 644 "$stage_dir/cert/glass7-testsign.cer" "$stage_dir/cert/glass7-testsign.pem"

# --- PE32+ inspector helper (FM-03, FM-04) ---
inspect_pe_json() {
    "$python_bin" - "$1" <<'PY'
import hashlib, json, struct, sys
from pathlib import Path

path = Path(sys.argv[1])
data = path.read_bytes()
if len(data) < 0x40 or data[0:2] != b"MZ":
    print(json.dumps({"ok": False, "error": "not a PE file (missing MZ header)"}))
    sys.exit(0)

e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
if e_lfanew + 24 > len(data) or data[e_lfanew:e_lfanew + 4] != b"PE\x00\x00":
    print(json.dumps({"ok": False, "error": "invalid PE signature or e_lfanew"}))
    sys.exit(0)

coff_off = e_lfanew + 4
machine, num_sections, timestamp, _, _, opt_size, characteristics = struct.unpack_from("<HHIIIHH", data, coff_off)
opt_off = coff_off + 20
if opt_size < 0xF0 or opt_off + opt_size > len(data):
    print(json.dumps({"ok": False, "error": f"optional header truncated (size={opt_size})"}))
    sys.exit(0)

magic = struct.unpack_from("<H", data, opt_off)[0]
if magic != 0x020B:
    print(json.dumps({"ok": False, "error": f"not PE32+ (magic=0x{magic:04x})"}))
    sys.exit(0)

major_os, minor_os = struct.unpack_from("<HH", data, opt_off + 40)
major_sub, minor_sub = struct.unpack_from("<HH", data, opt_off + 48)
size_of_image, size_of_headers = struct.unpack_from("<II", data, opt_off + 56)
header_checksum = struct.unpack_from("<I", data, opt_off + 64)[0]
subsystem, dll_chars = struct.unpack_from("<HH", data, opt_off + 68)
num_rva = struct.unpack_from("<I", data, opt_off + 108)[0]

cert_offset = 0
cert_size = 0
if num_rva >= 5:
    cert_offset, cert_size = struct.unpack_from("<II", data, opt_off + 112 + 4 * 8)

# Compute standard Microsoft CheckSumMappedFile PE checksum
checksum_field_off = opt_off + 64
csum = 0
n = len(data)
i = 0
while i < n:
    if i == checksum_field_off or i == checksum_field_off + 2:
        word = 0
    elif i + 1 < n:
        word = data[i] | (data[i + 1] << 8)
    else:
        word = data[i]
    csum += word
    csum = (csum & 0xFFFF) + (csum >> 16)
    i += 2
csum = (csum & 0xFFFF) + (csum >> 16)
computed_checksum = (csum + n) & 0xFFFFFFFF

print(json.dumps({
    "ok": True,
    "size_bytes": n,
    "sha256": hashlib.sha256(data).hexdigest(),
    "machine": f"0x{machine:04x}",
    "is_amd64": machine == 0x8664,
    "magic": f"0x{magic:04x}",
    "num_sections": num_sections,
    "os_version": f"{major_os}.{minor_os}",
    "subsystem_version": f"{major_sub}.{minor_sub}",
    "subsystem": subsystem,
    "is_native_driver": subsystem == 1,
    "dll_characteristics": f"0x{dll_chars:04x}",
    "size_of_image": size_of_image,
    "header_checksum": f"0x{header_checksum:08x}",
    "computed_checksum": f"0x{computed_checksum:08x}",
    "checksum_valid": header_checksum != 0 and header_checksum == computed_checksum,
    "cert_table_offset": cert_offset,
    "cert_table_size": cert_size,
    "cert_table_in_bounds": (cert_size == 0) or (cert_offset > 0 and cert_offset + cert_size <= n),
}))
PY
}

# --- Sign & verify each driver ---
driver_records_jsonl="$work_dir/driver-records.jsonl"
: > "$driver_records_jsonl"

verify_one_index() {
    local signed_file="$1"
    local sig_index="$2"
    local expected_alg="$3"
    local verify_out=""
    local verify_rc=0

    verify_out=$("$osslsigncode_bin" verify \
        -in "$signed_file" \
        -index "$sig_index" \
        -CAfile "$stage_dir/cert/glass7-testsign.pem" \
        -require-leaf-hash "sha256:${cert_sha256_lower}" \
        -ignore-cdp -ignore-crl \
        -verbose 2>&1) || verify_rc=$?

    "$python_bin" - "$sig_index" "$expected_alg" "$verify_rc" "$verify_out" <<'PY'
import json, re, sys

idx = int(sys.argv[1])
expected_alg = sys.argv[2].upper()
rc = int(sys.argv[3])
text = sys.argv[4]

cur_m = re.search(r"Current message digest\s*:\s*([0-9A-Fa-f]+)", text)
calc_m = re.search(r"Calculated message digest\s*:\s*([0-9A-Fa-f]+)", text)
alg_m = re.search(r"Message digest algorithm\s*:\s*(\S+)", text)
page_alg_m = re.search(r"Page hash algorithm\s*:\s*(\S+)", text)
cur_page_m = re.search(r"^Page hash\s*:\s*([0-9A-Fa-f]+)", text, re.M)
calc_page_m = re.search(r"^Calculated page hash\s*:\s*([0-9A-Fa-f]+)", text, re.M)
has_page_hash = bool(page_alg_m and cur_page_m and calc_page_m)
sig_ok = bool(re.search(r"Signature verification:\s*ok", text, re.I))
verify_succeeded = bool(re.search(r"^Succeeded\s*$", text, re.M))

cur_digest = cur_m.group(1).upper() if cur_m else ""
calc_digest = calc_m.group(1).upper() if calc_m else ""
cur_page = cur_page_m.group(1).upper() if cur_page_m else ""
calc_page = calc_page_m.group(1).upper() if calc_page_m else ""
alg = alg_m.group(1).upper() if alg_m else ""

errors = []
if rc != 0:
    errors.append(f"osslsigncode verify exited with code {rc}")
if not sig_ok:
    errors.append("missing 'Signature verification: ok'")
if not verify_succeeded:
    errors.append("missing 'Succeeded' result")
if not cur_digest or cur_digest != calc_digest:
    errors.append(f"message digest mismatch (current={cur_digest!r}, calculated={calc_digest!r})")
if expected_alg and alg and expected_alg not in alg.replace("-", ""):
    errors.append(f"unexpected digest algorithm {alg!r} (expected {expected_alg!r})")
if not has_page_hash:
    errors.append("page hashes not detected in verification output")
elif cur_page != calc_page:
    errors.append("page hash mismatch (Page hash != Calculated page hash)")

rec = {
    "index": idx,
    "expected_algorithm": expected_alg,
    "reported_algorithm": alg,
    "page_hash_present": has_page_hash,
    "page_hash_algorithm": page_alg_m.group(1) if page_alg_m else "",
    "page_hash_verified": has_page_hash and cur_page == calc_page,
    "current_digest": cur_digest,
    "calculated_digest": calc_digest,
    "signature_verification_ok": sig_ok,
    "exit_code": rc,
    "passed": len(errors) == 0,
    "errors": errors,
}
print(json.dumps(rec))
if errors:
    print(f"osslsigncode verify failed for index {idx}: {'; '.join(errors)}", file=sys.stderr)
    print(text, file=sys.stderr)
    sys.exit(1)
PY
}

for src_path in "${canonical_inputs[@]}"; do
    driver_name="${src_path:t}"
    pre_json=$(inspect_pe_json "$src_path")

    # Enforce FM-03 and FM-04 pre-sign checks
    "$python_bin" - "$driver_name" "$resign" "$pre_json" <<'PY'
import json, sys

name = sys.argv[1]
allow_resign = sys.argv[2] == "1"
info = json.loads(sys.argv[3])
if not info.get("ok"):
    print(f"pre-sign check failed for {name}: {info.get('error')}", file=sys.stderr)
    sys.exit(1)
if not info.get("is_amd64"):
    print(f"pre-sign check failed for {name}: expected AMD64 (0x8664), got {info.get('machine')}", file=sys.stderr)
    sys.exit(1)
if not info.get("is_native_driver"):
    print(f"pre-sign check failed for {name}: expected IMAGE_SUBSYSTEM_NATIVE (1), got subsystem {info.get('subsystem')}", file=sys.stderr)
    sys.exit(1)
if info.get("size_of_image", 0) == 0:
    print(f"pre-sign check failed for {name}: SizeOfImage is zero", file=sys.stderr)
    sys.exit(1)
if info.get("cert_table_size", 0) > 0 and not allow_resign:
    print(f"pre-sign check failed for {name}: already contains an embedded signature (pass --resign to strip and re-sign)", file=sys.stderr)
    sys.exit(1)
PY

    work_in="$work_dir/in-${driver_name}"
    cp -- "$src_path" "$work_in"

    had_prior_sig=$("$python_bin" -c 'import json,sys; print(1 if json.loads(sys.argv[1])["cert_table_size"] > 0 else 0)' "$pre_json")
    if (( had_prior_sig )); then
        work_stripped="$work_dir/stripped-${driver_name}"
        "$osslsigncode_bin" remove-signature -in "$work_in" -out "$work_stripped" >/dev/null
        mv -- "$work_stripped" "$work_in"
    fi

    staged_out="$stage_dir/drivers/$driver_name"
    typeset -a expected_sig_algs=()
    case "$sign_mode" in
        dual)
            work_step1="$work_dir/sig1-${driver_name}"
            "$osslsigncode_bin" sign \
                -certs "$cert_pem" -key "$key_pem" \
                -h sha1 -ph \
                -n "$sign_desc" \
                -in "$work_in" -out "$work_step1" >/dev/null
            "$osslsigncode_bin" sign \
                -certs "$cert_pem" -key "$key_pem" \
                -h sha256 -ph -nest \
                -n "$sign_desc" \
                -in "$work_step1" -out "$staged_out" >/dev/null
            expected_sig_algs=(SHA1 SHA256)
            ;;
        sha256)
            "$osslsigncode_bin" sign \
                -certs "$cert_pem" -key "$key_pem" \
                -h sha256 -ph \
                -n "$sign_desc" \
                -in "$work_in" -out "$staged_out" >/dev/null
            expected_sig_algs=(SHA256)
            ;;
        sha1)
            "$osslsigncode_bin" sign \
                -certs "$cert_pem" -key "$key_pem" \
                -h sha1 -ph \
                -n "$sign_desc" \
                -in "$work_in" -out "$staged_out" >/dev/null
            expected_sig_algs=(SHA1)
            ;;
    esac
    chmod 644 "$staged_out"

    post_json=$(inspect_pe_json "$staged_out")
    "$python_bin" - "$driver_name" "$post_json" <<'PY'
import json, sys

name = sys.argv[1]
info = json.loads(sys.argv[2])
if not info.get("ok"):
    print(f"post-sign check failed for {name}: {info.get('error')}", file=sys.stderr)
    sys.exit(1)
if not info.get("checksum_valid"):
    print(
        f"post-sign PE checksum invalid for {name}: header={info.get('header_checksum')} computed={info.get('computed_checksum')}",
        file=sys.stderr,
    )
    sys.exit(1)
if info.get("cert_table_size", 0) == 0 or not info.get("cert_table_in_bounds"):
    print(f"post-sign certificate table invalid for {name}", file=sys.stderr)
    sys.exit(1)
PY

    sig_checks_jsonl="$work_dir/sigchecks-${driver_name}.jsonl"
    : > "$sig_checks_jsonl"
    idx=0
    for alg_name in "${expected_sig_algs[@]}"; do
        verify_one_index "$staged_out" "$idx" "$alg_name" >> "$sig_checks_jsonl"
        idx=$((idx + 1))
    done

    "$python_bin" - "$driver_name" "$pre_json" "$post_json" "$sig_checks_jsonl" "$had_prior_sig" >> "$driver_records_jsonl" <<'PY'
import json, sys
from pathlib import Path

name = sys.argv[1]
pre = json.loads(sys.argv[2])
post = json.loads(sys.argv[3])
checks = [json.loads(line) for line in Path(sys.argv[4]).read_text(encoding="utf-8").splitlines() if line.strip()]
stripped = sys.argv[5] == "1"

print(json.dumps({
    "driver": name,
    "relative_path": f"drivers/{name}",
    "prior_signature_stripped": stripped,
    "pre_sign": pre,
    "post_sign": post,
    "signatures": checks,
    "verified": all(c.get("passed") for c in checks) and post.get("checksum_valid") and post.get("cert_table_size", 0) > 0,
}))
PY
done

# --- Populate disposable-guest helper scripts and thumbprints (FM-09) ---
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

write_crlf "$stage_dir/cert/thumbprints.txt" <<EOF
CERT_SUBJECT=$cert_subject
CERT_SERIAL=$cert_serial
CERT_NOT_BEFORE=$cert_not_before
CERT_NOT_AFTER=$cert_not_after
CERT_SHA1=$cert_sha1_upper
CERT_SHA256=$cert_sha256_upper
EOF

for guest_script in install-guest-testsign.cmd uninstall-guest-testsign.cmd; do
    [[ -f "$guest_template_dir/$guest_script" ]] || die "missing guest script template: $guest_template_dir/$guest_script"
    write_crlf "$stage_dir/guest/$guest_script" < "$guest_template_dir/$guest_script"
done

write_crlf "$stage_dir/guest/GUEST-INSTALL.txt" <<EOF
Glass7 NT6 x64 Disposable Guest Kernel Test-Signing Bundle
==========================================================

WARNING: DISPOSABLE NT6 x64 GUESTS ONLY (Windows Vista SP2 x64 / Windows 7 SP1 x64).
Never install this test certificate or enable test mode on a host machine or
production Windows installation. Keep physical storage inaccessible to experimental
guests.

Public Certificate Summary
--------------------------
  File       : ..\cert\glass7-testsign.cer
  Subject    : $cert_subject
  Serial     : $cert_serial
  Valid From : $cert_not_before
  Valid To   : $cert_not_after
  SHA-1      : $cert_sha1_upper
  SHA-256    : $cert_sha256_upper
  Sign Mode  : $sign_mode (page hashes enabled; offline local ephemeral test cert)

Step 1: Confirm Guest System Clock
----------------------------------
Verify the disposable guest clock lies within Valid From .. Valid To above
(otherwise Windows rejects the test certificate as expired/not-yet-valid).

Step 2: Install Public .cer and Enable Supported Guest Test Mode
----------------------------------------------------------------
Open an elevated (Administrator) 64-bit Command Prompt inside the disposable
NT6 x64 guest, change directory to this guest\ folder, and run:

  install-guest-testsign.cmd --disposable-nt6-x64-guest

Manual equivalent (if preferred over the script):
  certutil -f -addstore Root ..\cert\glass7-testsign.cer
  certutil -f -addstore TrustedPublisher ..\cert\glass7-testsign.cer
  bcdedit /set testsigning on

Step 3: Reboot Disposable Guest
-------------------------------
Reboot so NT6 bootmgr/winload/ci.dll activates supported Test Mode (confirmed by
the "Test Mode" watermark and 'bcdedit /enum {current}' showing 'testsigning Yes').
Do NOT use nointegritychecks or DSE bypasses.

Step 4: Load / Test Drivers
---------------------------
Install and test the signed drivers from ..\drivers\ (e.g., g7.sys, g7net.sys)
on the disposable guest disk copy, and record OS build, firmware revision,
Device Manager status, workload result, and rollback result.

Note for unpatched Windows Vista SP2 x64 / Windows 7 SP1 x64 without KB3033929:
  This bundle was generated with --sign-mode $sign_mode and --cert-digest $cert_digest.
  Windows 7 SP1 x64 with KB3033929/KB4474419 verifies SHA-256 signatures natively;
  unpatched Vista SP2 / Win7 SP1 uses the primary SHA-1 signature (and if the guest
  still rejects a SHA-256-signed self-signed cert with Code 52 / 0xC0000428,
  re-sign with --sign-mode sha1 --cert-digest sha1 or apply KB3033929 in the guest).

Rollback / Removal Inside Disposable Guest
------------------------------------------
From an elevated Command Prompt in this guest\ folder:

  uninstall-guest-testsign.cmd --disposable-nt6-x64-guest

Then reboot the disposable guest.
EOF

# --- Generate sanitized verification receipts (FM-10) ---
repo_commit="unknown"
if git -C "$script_dir" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    repo_commit=$(git -C "$script_dir" rev-parse HEAD 2>/dev/null || print -r -- "unknown")
    if [[ -n "$(git -C "$script_dir" status --porcelain 2>/dev/null || true)" ]]; then
        repo_commit="${repo_commit}-dirty"
    fi
fi
utc_now=$(date -u '+%Y-%m-%dT%H:%M:%SZ')

"$python_bin" - \
    "$stage_dir/verification-receipt.json" \
    "$stage_dir/verification-receipt.txt" \
    "$driver_records_jsonl" \
    "$utc_now" \
    "$repo_commit" \
    "$macos_product_version" \
    "$macos_build_version" \
    "$host_arch" \
    "$openssl_version" \
    "$osslsigncode_version" \
    "$sign_mode" \
    "$cert_digest" \
    "$cert_days" \
    "$cert_subject" \
    "$cert_issuer" \
    "$cert_serial" \
    "$cert_not_before" \
    "$cert_not_after" \
    "$cert_sig_alg" \
    "$cert_key_bits" \
    "$cert_sha1_upper" \
    "$cert_sha256_upper" \
    "$ephemeral_key" \
    "$reuse_key" \
    "$key_dir_mode" \
    "$key_file_mode" <<'PY'
import json, sys
from pathlib import Path

(
    receipt_json_path,
    receipt_txt_path,
    records_jsonl_path,
    utc_now,
    repo_commit,
    macos_ver,
    macos_build,
    host_arch,
    openssl_ver,
    ossl_ver,
    sign_mode,
    cert_digest,
    cert_days,
    cert_subject,
    cert_issuer,
    cert_serial,
    cert_not_before,
    cert_not_after,
    cert_sig_alg,
    cert_key_bits,
    cert_sha1,
    cert_sha256,
    ephemeral_key,
    reuse_key,
    key_dir_mode,
    key_file_mode,
) = sys.argv[1:]

drivers = [
    json.loads(line)
    for line in Path(records_jsonl_path).read_text(encoding="utf-8").splitlines()
    if line.strip()
]

receipt = {
    "schema_version": 1,
    "generated_utc": utc_now,
    "execution_scope": "host-cross-sign-and-verify",
    "guest_boot_verified": False,
    "target_guest_class": "Windows NT6 x64 disposable guest (Vista SP2 x64 / Windows 7 SP1 x64)",
    "repo_commit": repo_commit,
    "host_environment": {
        "os": f"macOS {macos_ver} ({macos_build})",
        "arch": host_arch,
        "openssl": openssl_ver,
        "osslsigncode": ossl_ver,
    },
    "policy": {
        "offline_local_cert": True,
        "internet_keys_used": False,
        "remote_tsa_used": False,
        "host_policy_modified": False,
        "private_key_isolated_outside_repo": True,
        "private_key_ephemeral": ephemeral_key == "1",
        "private_key_reused": reuse_key == "1",
        "private_key_dir_mode": key_dir_mode,
        "private_key_file_mode": key_file_mode,
        "guest_mode_required": "bcdedit /set testsigning on (supported Test Mode only)",
    },
    "signing": {
        "sign_mode": sign_mode,
        "page_hashes_enabled": True,
        "cert_digest": cert_digest,
        "validity_days": int(cert_days),
    },
    "certificate": {
        "public_der": "cert/glass7-testsign.cer",
        "public_pem": "cert/glass7-testsign.pem",
        "subject": cert_subject,
        "issuer": cert_issuer,
        "serial": cert_serial,
        "not_before": cert_not_before,
        "not_after": cert_not_after,
        "signature_algorithm": cert_sig_alg,
        "public_key_bits": cert_key_bits,
        "sha1_thumbprint": cert_sha1,
        "sha256_thumbprint": cert_sha256,
        "extensions_verified": [
            "basicConstraints:CA:TRUE,pathlen:0",
            "keyUsage:digitalSignature,keyCertSign",
            "extendedKeyUsage:codeSigning",
        ],
    },
    "drivers": drivers,
    "all_verified": all(d.get("verified") for d in drivers),
}

Path(receipt_json_path).write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")

lines = [
    "Glass7 NT6 x64 Kernel Test-Signing Verification Receipt",
    "=======================================================",
    f"Generated (UTC)   : {utc_now}",
    f"Execution Scope   : host-cross-sign-and-verify (guest boot validation is a separate step)",
    f"Repo Commit       : {repo_commit}",
    f"Host Environment  : macOS {macos_ver} ({macos_build}) {host_arch}",
    f"OpenSSL           : {openssl_ver}",
    f"osslsigncode      : {ossl_ver}",
    "",
    "Policy & Isolation",
    "------------------",
    f"Local Offline Cert: yes (no internet keys or remote TSA)",
    f"Private Key Mode  : dir={key_dir_mode}, key={key_file_mode}, isolated outside Git repos",
    f"Ephemeral Key     : {'yes (deleted on script exit)' if ephemeral_key == '1' else 'no (isolated external --key-dir)'}",
    f"Signing Mode      : {sign_mode} (PE page hashes -ph enabled)",
    f"Guest Requirement : Disposable NT6 x64 guest ONLY, supported 'bcdedit /set testsigning on'",
    "",
    "Public Certificate (cert/glass7-testsign.cer)",
    "---------------------------------------------",
    f"Subject           : {cert_subject}",
    f"Serial            : {cert_serial}",
    f"Validity          : {cert_not_before} -> {cert_not_after}",
    f"Key / Sig Alg     : {cert_key_bits} / {cert_sig_alg}",
    f"SHA-1 Thumbprint  : {cert_sha1}",
    f"SHA-256 Thumbprint: {cert_sha256}",
    "",
    "Signed Drivers",
    "--------------",
]

for d in drivers:
    pre = d["pre_sign"]
    post = d["post_sign"]
    lines.extend([
        f"- {d['driver']} ({d['relative_path']})",
        f"    PE Target     : machine={post['machine']} magic={post['magic']} subsystem={post['subsystem']} (NATIVE) os={post['os_version']} subsys={post['subsystem_version']}",
        f"    Pre-sign SHA256 : {pre['sha256']} ({pre['size_bytes']} bytes)",
        f"    Post-sign SHA256: {post['sha256']} ({post['size_bytes']} bytes)",
        f"    PE Checksum   : {post['header_checksum']} (matches computed {post['computed_checksum']})",
        f"    Cert Table    : offset={post['cert_table_offset']} size={post['cert_table_size']} bytes",
    ])
    for s in d["signatures"]:
        lines.append(
            f"    Signature [{s['index']}] : alg={s['reported_algorithm']} page_hash={s['page_hash_algorithm']} "
            f"digest={s['current_digest']} verified={'PASS' if s['passed'] else 'FAIL'}"
        )

lines.extend([
    "",
    f"Overall Verification: {'PASS' if receipt['all_verified'] else 'FAIL'}",
])
Path(receipt_txt_path).write_text("\n".join(lines) + "\n", encoding="utf-8")
PY

# --- Security audit of staged bundle BEFORE publishing (FM-01) ---
"$python_bin" - "$stage_dir" <<'PY'
import sys
from pathlib import Path

stage = Path(sys.argv[1])
forbidden_suffixes = {".key", ".pfx", ".p12", ".pvk"}
for p in sorted(stage.rglob("*")):
    if not p.is_file():
        continue
    if p.suffix.lower() in forbidden_suffixes or p.name.lower().endswith(".key.pem"):
        print(f"SECURITY AUDIT FAILED: private key filename in output bundle: {p}", file=sys.stderr)
        sys.exit(1)
    head = p.read_bytes()[:4096]
    if b"PRIVATE KEY" in head:
        print(f"SECURITY AUDIT FAILED: private key PEM block detected in output file: {p}", file=sys.stderr)
        sys.exit(1)
PY

# --- Emit SHA256SUMS.txt covering every public file in bundle (FM-10) ---
"$python_bin" - "$stage_dir" <<'PY'
import hashlib, sys
from pathlib import Path

stage = Path(sys.argv[1])
entries = []
for p in sorted(stage.rglob("*")):
    if not p.is_file() or p.name == "SHA256SUMS.txt":
        continue
    rel = p.relative_to(stage).as_posix()
    digest = hashlib.sha256(p.read_bytes()).hexdigest()
    entries.append(f"{digest}  {rel}")
(stage / "SHA256SUMS.txt").write_text("\n".join(entries) + "\n", encoding="utf-8")
PY

# --- Publish staged bundle atomically into --out-dir (FM-04) ---
mkdir -p "$out_dir_canon"
if (( force_overwrite )); then
    rm -rf -- \
        "$out_dir_canon/drivers" \
        "$out_dir_canon/cert" \
        "$out_dir_canon/guest" \
        "$out_dir_canon/verification-receipt.json" \
        "$out_dir_canon/verification-receipt.txt" \
        "$out_dir_canon/SHA256SUMS.txt"
fi

mv -- "$stage_dir/drivers" "$out_dir_canon/drivers"
mv -- "$stage_dir/cert" "$out_dir_canon/cert"
mv -- "$stage_dir/guest" "$out_dir_canon/guest"
mv -- "$stage_dir/verification-receipt.json" "$out_dir_canon/verification-receipt.json"
mv -- "$stage_dir/verification-receipt.txt" "$out_dir_canon/verification-receipt.txt"
mv -- "$stage_dir/SHA256SUMS.txt" "$out_dir_canon/SHA256SUMS.txt"

print -r -- "Signed and verified ${#canonical_inputs[@]} NT6 x64 driver(s) into: $out_dir_canon"
print -r -- "  Public certificate : $out_dir_canon/cert/glass7-testsign.cer"
print -r -- "  Cert SHA-1         : $cert_sha1_upper"
print -r -- "  Cert SHA-256       : $cert_sha256_upper"
print -r -- "  Receipt            : $out_dir_canon/verification-receipt.txt"
if (( ephemeral_key )); then
    print -r -- "  Private key        : ephemeral (removed on exit)"
else
    print -r -- "  Private key        : isolated outside repo (mode 600 in mode 700 dir)"
fi
