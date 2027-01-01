// SPDX-License-Identifier: MIT
// Narrowly scoped Windows 7 x64 Glass7 G7VBE display-driver health and update.
// Freestanding MinGW (-nostdlib) implementation: no CRT, no external commands,
// no new trust, no trust bypass, no automatic restart, no private data output.
#define WINVER        0x0600
#define _WIN32_WINNT  0x0600
#define NTDDI_VERSION 0x06000000
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <wintrust.h>
#include <softpub.h>
#include <mscat.h>
#include <mssip.h>
#include <aclapi.h>

#include "display_update.h"

__declspec(dllimport) LONG NTAPI RtlGetVersion(OSVERSIONINFOW *);

/* Fixed hardware and driver identity matching drivers/graphics/vbe/g7vbe.inf */
static const GUID k_guid_devclass_display = {
    0x4d36e968u, 0xe325u, 0x11ceu,
    {0xbfu, 0xc1u, 0x08u, 0x00u, 0x2bu, 0xe1u, 0x03u, 0x18u}
};

static const WCHAR k_target_hwid[]      = L"PCI\\VEN_1234&DEV_1111";
static const WCHAR k_target_hwid_pfx[]  = L"PCI\\VEN_1234&DEV_1111&";
static const WCHAR k_expected_service[] = L"G7VBE";
static const WCHAR k_expected_provider[]= L"Glass7";
static const WCHAR k_expected_disp[]    = L"g7disp";
static const WCHAR k_expected_class[]   = L"Display";
static const WCHAR k_expected_clsg[]    = L"{4D36E968-E325-11CE-BFC1-08002BE10318}";
static const WCHAR k_expected_sig[]     = L"$Windows NT$";
static const WCHAR k_cat_name[]         = L"g7vbe.cat";
static const WCHAR k_inf_name[]         = L"g7vbe.inf";
static const WCHAR k_sys_name[]         = L"g7vbe.sys";
static const WCHAR k_dll_name[]         = L"g7disp.dll";

/* Fixed staging locations (admin-ACL protected by external transport) */
static const WCHAR k_progfiles_dir[] = L"C:\\Program Files";
static const WCHAR k_parent_dir[]    = L"C:\\Program Files\\Glass7 Control";
static const WCHAR k_staged_dir[]    = L"C:\\Program Files\\Glass7 Control\\Display";
static const WCHAR k_staged_inf[]    = L"C:\\Program Files\\Glass7 Control\\Display\\g7vbe.inf";
static const WCHAR k_staged_cat[]    = L"C:\\Program Files\\Glass7 Control\\Display\\g7vbe.cat";
static const WCHAR k_staged_sys[]    = L"C:\\Program Files\\Glass7 Control\\Display\\g7vbe.sys";
static const WCHAR k_staged_dll[]    = L"C:\\Program Files\\Glass7 Control\\Display\\g7disp.dll";

#define DU_MAX_FILE_BYTES (16u * 1024u * 1024u)
#define DU_MAX_CAT_MEMBERS 64u
#define DU_MAX_CAND_TAGS   4u
#define DU_MAX_TAG_CHARS   128u
#define DU_PATH_CAP        520u

#ifndef DN_STARTED
#define DN_STARTED 0x00000008u
#endif
#ifndef DN_HAS_PROBLEM
#define DN_HAS_PROBLEM 0x00000400u
#endif
#ifndef DN_NEED_RESTART
#define DN_NEED_RESTART 0x00000100u
#endif
#ifndef CM_PROB_NEED_RESTART
#define CM_PROB_NEED_RESTART 14u
#endif
#ifndef ERROR_AUTHENTICODE_TRUSTED_PUBLISHER
#define ERROR_AUTHENTICODE_TRUSTED_PUBLISHER 0xE0000241u
#endif
#ifndef ERROR_NO_SUCH_DEVINST
#define ERROR_NO_SUCH_DEVINST 0xE000020Bu
#endif
#ifndef TRUST_E_NOSIGNATURE
#define TRUST_E_NOSIGNATURE ((LONG)0x800B0100L)
#endif

/* =========================================================================
 * Freestanding memory, wide-string, and bounded ASCII formatter helpers
 * ========================================================================= */

static void du_zero(void *dst, SIZE_T len)
{
    volatile unsigned char *p = (volatile unsigned char *)dst;
    while (len--)
        *p++ = 0u;
}

static void du_copy(void *dst, const void *src, SIZE_T len)
{
    volatile unsigned char *d = (volatile unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (len--)
        *d++ = *s++;
}

static BOOL du_mem_eq(const void *a, const void *b, SIZE_T len)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (len--) {
        if (*pa++ != *pb++)
            return FALSE;
    }
    return TRUE;
}

static void *du_alloc(SIZE_T bytes)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes);
}

static void du_free(void *ptr)
{
    if (ptr)
        HeapFree(GetProcessHeap(), 0u, ptr);
}

static WCHAR du_wlower(WCHAR c)
{
    return (c >= L'A' && c <= L'Z') ? (WCHAR)(c + (L'a' - L'A')) : c;
}

static DWORD du_wcslen(const WCHAR *s)
{
    DWORD n = 0u;
    if (!s)
        return 0u;
    while (s[n] != L'\0')
        n++;
    return n;
}

static BOOL du_wcsieq(const WCHAR *a, const WCHAR *b)
{
    if (!a || !b)
        return FALSE;
    while (*a != L'\0' && *b != L'\0') {
        if (du_wlower(*a) != du_wlower(*b))
            return FALSE;
        a++;
        b++;
    }
    return (*a == L'\0' && *b == L'\0');
}

static BOOL du_wcsiprefix(const WCHAR *s, const WCHAR *pfx)
{
    if (!s || !pfx)
        return FALSE;
    while (*pfx != L'\0') {
        if (*s == L'\0' || du_wlower(*s) != du_wlower(*pfx))
            return FALSE;
        s++;
        pfx++;
    }
    return TRUE;
}

static BOOL du_wcscpy_s(WCHAR *dst, DWORD cap, const WCHAR *src)
{
    DWORD i = 0u;
    if (!dst || cap == 0u || !src)
        return FALSE;
    while (src[i] != L'\0') {
        if (i + 1u >= cap) {
            dst[0] = L'\0';
            return FALSE;
        }
        dst[i] = src[i];
        i++;
    }
    dst[i] = L'\0';
    return TRUE;
}

static BOOL du_wcscat_s(WCHAR *dst, DWORD cap, const WCHAR *src)
{
    DWORD len;
    if (!dst || cap == 0u || !src)
        return FALSE;
    len = du_wcslen(dst);
    if (len >= cap)
        return FALSE;
    return du_wcscpy_s(dst + len, cap - len, src);
}

static BOOL du_join_path(WCHAR *dst, DWORD cap, const WCHAR *dir, const WCHAR *rel)
{
    DWORD dlen;
    if (!du_wcscpy_s(dst, cap, dir))
        return FALSE;
    dlen = du_wcslen(dst);
    if (dlen > 0u && dst[dlen - 1u] != L'\\') {
        if (!du_wcscat_s(dst, cap, L"\\"))
            return FALSE;
    }
    return du_wcscat_s(dst, cap, rel);
}

/* Safe bounded ASCII key=unsigneddecimal builder (never exceeds DISPLAY_OUT_MAX) */
typedef struct {
    char *buf;
    DWORD len;
} DU_OUT;

static void du_out_init(DU_OUT *o, char *buf)
{
    o->buf = buf;
    o->len = 0u;
    buf[0] = '\0';
}

static void du_out_kv(DU_OUT *o, const char *key, DWORD val)
{
    char digits[12];
    DWORD klen = 0u;
    DWORD nd = 0u;
    DWORD need;
    DWORD pos;

    while (key[klen] != '\0')
        klen++;
    if (val == 0u) {
        digits[nd++] = '0';
    } else {
        DWORD tmp = val;
        while (tmp > 0u && nd < 10u) {
            digits[nd++] = (char)('0' + (tmp % 10u));
            tmp /= 10u;
        }
    }

    need = (o->len > 0u ? 1u : 0u) + klen + 1u + nd;
    if (o->len + need > DISPLAY_OUT_MAX)
        return;

    pos = o->len;
    if (pos > 0u)
        o->buf[pos++] = ' ';
    for (DWORD i = 0u; i < klen; i++)
        o->buf[pos++] = key[i];
    o->buf[pos++] = '=';
    while (nd > 0u)
        o->buf[pos++] = digits[--nd];
    o->buf[pos] = '\0';
    o->len = pos;
}

static DWORD du_clamp(DWORD v, DWORD max_v)
{
    return (v > max_v) ? max_v : v;
}

/* =========================================================================
 * Version parsing and OS / privilege checks
 * ========================================================================= */

typedef struct {
    WORD v[4];
    BOOL valid;
} DU_VER;

static BOOL du_parse_version(const WCHAR *s, DU_VER *out)
{
    du_zero(out, sizeof(*out));
    if (!s || s[0] == L'\0')
        return FALSE;

    for (unsigned part = 0u; part < 4u; part++) {
        DWORD acc = 0u;
        unsigned digits = 0u;
        while (*s >= L'0' && *s <= L'9') {
            acc = acc * 10u + (DWORD)(*s - L'0');
            if (acc > 65535u)
                return FALSE;
            s++;
            digits++;
        }
        if (digits == 0u)
            return FALSE;
        out->v[part] = (WORD)acc;
        if (part < 3u) {
            if (*s != L'.')
                return FALSE;
            s++;
        } else if (*s != L'\0') {
            return FALSE;
        }
    }
    out->valid = TRUE;
    return TRUE;
}

static DWORD du_check_win7_x64(void)
{
    OSVERSIONINFOW os;
    SYSTEM_INFO si;

    du_zero(&os, sizeof(os));
    os.dwOSVersionInfoSize = sizeof(os);
    if (RtlGetVersion(&os) != 0)
        return ERROR_OLD_WIN_VERSION;
    if (os.dwPlatformId != VER_PLATFORM_WIN32_NT ||
        os.dwMajorVersion != 6u || os.dwMinorVersion != 1u)
        return ERROR_OLD_WIN_VERSION;

    du_zero(&si, sizeof(si));
    GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture != PROCESSOR_ARCHITECTURE_AMD64)
        return ERROR_NOT_SUPPORTED;
    return ERROR_SUCCESS;
}

static DWORD du_check_admin(void)
{
    SID_IDENTIFIER_AUTHORITY nt_auth = SECURITY_NT_AUTHORITY;
    PSID admin_sid = NULL;
    BOOL is_admin = FALSE;
    DWORD err = ERROR_SUCCESS;

    if (!AllocateAndInitializeSid(&nt_auth, 2u, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0u, 0u, 0u, 0u, 0u, 0u,
                                  &admin_sid))
        return GetLastError();

    if (!CheckTokenMembership(NULL, admin_sid, &is_admin))
        err = GetLastError();
    else if (!is_admin)
        err = ERROR_ACCESS_DENIED;

    FreeSid(admin_sid);
    return err;
}

/* =========================================================================
 * File / directory / ACL validation (no symlinks, admin-protected DACL)
 * ========================================================================= */

static DWORD du_check_dacl_no_nonadmin_write(HANDLE h, BOOL is_dir)
{
    static const WELL_KNOWN_SID_TYPE k_nonadmin_sids[] = {
        WinWorldSid,
        WinBuiltinUsersSid,
        WinAuthenticatedUserSid,
        WinBuiltinGuestsSid,
        WinAnonymousSid,
        WinInteractiveSid,
        WinBuiltinPowerUsersSid
    };
    const DWORD write_mask =
        FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
        FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER |
        GENERIC_WRITE | GENERIC_ALL | (is_dir ? FILE_DELETE_CHILD : 0u);

    PSECURITY_DESCRIPTOR sd = NULL;
    PACL dacl = NULL;
    ACL_SIZE_INFORMATION info;
    BYTE sid_buf[SECURITY_MAX_SID_SIZE];
    DWORD err;

    err = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                          NULL, NULL, &dacl, NULL, &sd);
    if (err != ERROR_SUCCESS)
        return err;

    if (!dacl) {
        LocalFree(sd);
        return ERROR_INVALID_ACL;
    }

    du_zero(&info, sizeof(info));
    if (!GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
        err = GetLastError();
        LocalFree(sd);
        return err ? err : ERROR_INVALID_ACL;
    }

    for (DWORD i = 0u; i < info.AceCount; i++) {
        LPVOID raw_ace = NULL;
        PACE_HEADER hdr;
        if (!GetAce(dacl, i, &raw_ace) || !raw_ace) {
            err = ERROR_INVALID_ACL;
            break;
        }
        hdr = (PACE_HEADER)raw_ace;
        if ((hdr->AceFlags & INHERIT_ONLY_ACE) != 0u)
            continue;
        if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;

        ACCESS_ALLOWED_ACE *ace = (ACCESS_ALLOWED_ACE *)raw_ace;
        if ((ace->Mask & write_mask) == 0u)
            continue;

        PSID ace_sid = (PSID)&ace->SidStart;
        for (unsigned k = 0u; k < (unsigned)(sizeof(k_nonadmin_sids) / sizeof(k_nonadmin_sids[0])); k++) {
            DWORD sid_sz = sizeof(sid_buf);
            if (CreateWellKnownSid(k_nonadmin_sids[k], NULL, (PSID)sid_buf, &sid_sz) &&
                EqualSid(ace_sid, (PSID)sid_buf)) {
                LocalFree(sd);
                return ERROR_INVALID_ACL;
            }
        }
    }

    LocalFree(sd);
    return err;
}

static DWORD du_check_safe_dir(const WCHAR *path, BOOL check_acl)
{
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION fi;
    DWORD err = ERROR_SUCCESS;

    h = CreateFileW(path, READ_CONTROL | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        return err ? err : ERROR_PATH_NOT_FOUND;
    }

    du_zero(&fi, sizeof(fi));
    if (!GetFileInformationByHandle(h, &fi)) {
        err = GetLastError();
    } else if ((fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u ||
               (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        err = ERROR_INVALID_DATA;
    } else if (check_acl) {
        err = du_check_dacl_no_nonadmin_write(h, TRUE);
    }

    CloseHandle(h);
    return err;
}

static DWORD du_open_safe_file(const WCHAR *path, BOOL check_acl, HANDLE *out_h)
{
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION fi;
    DWORD access = GENERIC_READ | (check_acl ? READ_CONTROL : 0u);
    /* For staged files (check_acl), deny write/delete sharing to prevent tampering. */
    DWORD share = check_acl ? FILE_SHARE_READ : (FILE_SHARE_READ | FILE_SHARE_DELETE);
    DWORD err;

    *out_h = INVALID_HANDLE_VALUE;
    h = CreateFileW(path, access, share,
                    NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                    NULL);
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        return err ? err : ERROR_FILE_NOT_FOUND;
    }

    du_zero(&fi, sizeof(fi));
    if (!GetFileInformationByHandle(h, &fi)) {
        err = GetLastError();
        CloseHandle(h);
        return err ? err : ERROR_INVALID_DATA;
    }

    if ((fi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
        CloseHandle(h);
        return ERROR_INVALID_DATA;
    }

    if (fi.nFileSizeHigh != 0u || fi.nFileSizeLow == 0u || fi.nFileSizeLow > DU_MAX_FILE_BYTES) {
        CloseHandle(h);
        return ERROR_INVALID_DATA;
    }

    if (check_acl) {
        err = du_check_dacl_no_nonadmin_write(h, FALSE);
        if (err != ERROR_SUCCESS) {
            CloseHandle(h);
            return err;
        }
    }

    *out_h = h;
    return ERROR_SUCCESS;
}

static BOOL du_staged_files_present(void)
{
    static const WCHAR *const k_files[4] = {
        k_staged_inf, k_staged_cat, k_staged_sys, k_staged_dll
    };
    if (du_check_safe_dir(k_progfiles_dir, FALSE) != ERROR_SUCCESS ||
        du_check_safe_dir(k_parent_dir, FALSE) != ERROR_SUCCESS ||
        du_check_safe_dir(k_staged_dir, FALSE) != ERROR_SUCCESS)
        return FALSE;

    for (unsigned i = 0u; i < 4u; i++) {
        HANDLE h = INVALID_HANDLE_VALUE;
        if (du_open_safe_file(k_files[i], FALSE, &h) != ERROR_SUCCESS)
            return FALSE;
        CloseHandle(h);
    }
    return TRUE;
}

static BOOL du_files_byte_equal(const WCHAR *path_a, HANDLE hb)
{
    HANDLE ha = INVALID_HANDLE_VALUE;
    BYTE *buf_a = NULL;
    BYTE *buf_b = NULL;
    LARGE_INTEGER zero;
    BOOL eq = FALSE;

    if (du_open_safe_file(path_a, FALSE, &ha) != ERROR_SUCCESS)
        return FALSE;

    buf_a = (BYTE *)du_alloc(4096u);
    buf_b = (BYTE *)du_alloc(4096u);
    if (!buf_a || !buf_b)
        goto out;

    zero.QuadPart = 0;
    if (!SetFilePointerEx(ha, zero, NULL, FILE_BEGIN) ||
        !SetFilePointerEx(hb, zero, NULL, FILE_BEGIN))
        goto out;

    for (;;) {
        DWORD ra = 0u, rb = 0u;
        if (!ReadFile(ha, buf_a, 4096u, &ra, NULL) ||
            !ReadFile(hb, buf_b, 4096u, &rb, NULL))
            goto out;
        if (ra != rb)
            goto out;
        if (ra == 0u) {
            eq = TRUE;
            break;
        }
        if (!du_mem_eq(buf_a, buf_b, ra))
            goto out;
    }

out:
    zero.QuadPart = 0;
    (void)SetFilePointerEx(hb, zero, NULL, FILE_BEGIN);
    du_free(buf_b);
    du_free(buf_a);
    CloseHandle(ha);
    return eq;
}

/* =========================================================================
 * Windows catalog and Authenticode signature validation (no trust bypass)
 * ========================================================================= */

static const GUID k_guid_wvt_generic_v2 = WINTRUST_ACTION_GENERIC_VERIFY_V2;

static LONG du_wvt_file(const WCHAR *path, HANDLE hfile)
{
    GUID action;
    WINTRUST_FILE_INFO wfi;
    WINTRUST_DATA wd;
    LARGE_INTEGER zero;
    LONG status;

    du_copy(&action, &k_guid_wvt_generic_v2, sizeof(action));
    zero.QuadPart = 0;
    if (hfile != INVALID_HANDLE_VALUE && hfile != NULL)
        (void)SetFilePointerEx(hfile, zero, NULL, FILE_BEGIN);

    du_zero(&wfi, sizeof(wfi));
    wfi.cbStruct = sizeof(wfi);
    wfi.pcwszFilePath = path;
    wfi.hFile = (hfile != INVALID_HANDLE_VALUE) ? hfile : NULL;

    du_zero(&wd, sizeof(wd));
    wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &wfi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    status = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    return status;
}

static LONG du_wvt_catalog_member(const WCHAR *cat_path, const WCHAR *member_tag,
                                  const WCHAR *file_path, HANDLE hfile)
{
    GUID action;
    WINTRUST_CATALOG_INFO wci;
    WINTRUST_DATA wd;
    LARGE_INTEGER zero;
    LONG status;

    du_copy(&action, &k_guid_wvt_generic_v2, sizeof(action));
    zero.QuadPart = 0;
    (void)SetFilePointerEx(hfile, zero, NULL, FILE_BEGIN);

    du_zero(&wci, sizeof(wci));
    wci.cbStruct = sizeof(wci);
    wci.pcwszCatalogFilePath = cat_path;
    wci.pcwszMemberTag = member_tag;
    wci.pcwszMemberFilePath = file_path;
    wci.hMemberFile = hfile;
    wci.pbCalculatedFileHash = NULL;
    wci.cbCalculatedFileHash = 0u;

    du_zero(&wd, sizeof(wd));
    wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_CATALOG;
    wd.pCatalog = &wci;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    status = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    return status;
}

static BOOL du_cat_attr_matches_name(CRYPTCATATTRIBUTE *attr, const WCHAR *expected)
{
    const WCHAR *wval;
    DWORD wlen;
    DWORD elen;

    if (!attr || !attr->pbValue || !expected)
        return FALSE;
    if (attr->cbValue < sizeof(WCHAR) || (attr->cbValue & 1u) != 0u ||
        attr->cbValue > 520u)
        return FALSE;

    wval = (const WCHAR *)attr->pbValue;
    wlen = attr->cbValue / (DWORD)sizeof(WCHAR);
    while (wlen > 0u && wval[wlen - 1u] == L'\0')
        wlen--;

    elen = du_wcslen(expected);
    if (wlen != elen)
        return FALSE;
    for (DWORD i = 0u; i < wlen; i++) {
        if (du_wlower(wval[i]) != du_wlower(expected[i]))
            return FALSE;
    }
    return TRUE;
}

typedef struct {
    WCHAR tags[DU_MAX_CAND_TAGS][DU_MAX_TAG_CHARS];
    DWORD count;
} DU_CAT_TAGS;

static DWORD du_verify_file_in_catalog(const WCHAR *cat_path, const WCHAR *file_path,
                                       const WCHAR *expected_file_attr, HANDLE hfile)
{
    BYTE hash[64];
    DWORD hash_len = sizeof(hash);
    BOOL have_hash = FALSE;
    LARGE_INTEGER zero;
    HANDLE hcat;
    DU_CAT_TAGS *cands;
    CRYPTCATMEMBER *member = NULL;
    DWORD inspected = 0u;
    DWORD last_err = (DWORD)TRUST_E_NOSIGNATURE;

    zero.QuadPart = 0;
    (void)SetFilePointerEx(hfile, zero, NULL, FILE_BEGIN);
    if (CryptCATAdminCalcHashFromFileHandle(hfile, &hash_len, hash, 0u) &&
        hash_len > 0u && hash_len <= sizeof(hash)) {
        have_hash = TRUE;
    }
    (void)SetFilePointerEx(hfile, zero, NULL, FILE_BEGIN);

    cands = (DU_CAT_TAGS *)du_alloc(sizeof(*cands));
    if (!cands)
        return ERROR_OUTOFMEMORY;

    hcat = CryptCATOpen((LPWSTR)cat_path, CRYPTCAT_OPEN_EXISTING, 0u, 0u, 0u);
    if (hcat == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        du_free(cands);
        return err ? err : (DWORD)TRUST_E_NOSIGNATURE;
    }

    while (inspected < DU_MAX_CAT_MEMBERS && cands->count < DU_MAX_CAND_TAGS) {
        BOOL match = FALSE;
        member = CryptCATEnumerateMember(hcat, member);
        if (!member)
            break;
        inspected++;

        if (!member->pwszReferenceTag || member->pwszReferenceTag[0] == L'\0')
            continue;

        if (have_hash && member->pIndirectData &&
            member->pIndirectData->Digest.pbData &&
            member->pIndirectData->Digest.cbData == hash_len &&
            du_mem_eq(member->pIndirectData->Digest.pbData, hash, hash_len)) {
            match = TRUE;
        }
        if (!match && expected_file_attr) {
            CRYPTCATATTRIBUTE *attr =
                CryptCATGetAttrInfo(hcat, member, (LPWSTR)L"File");
            if (du_cat_attr_matches_name(attr, expected_file_attr))
                match = TRUE;
        }

        if (match) {
            if (du_wcscpy_s(cands->tags[cands->count], DU_MAX_TAG_CHARS,
                            member->pwszReferenceTag)) {
                cands->count++;
            }
        }
    }
    CryptCATClose(hcat);

    if (cands->count == 0u) {
        du_free(cands);
        return (DWORD)TRUST_E_NOSIGNATURE;
    }

    for (DWORD i = 0u; i < cands->count; i++) {
        LONG st = du_wvt_catalog_member(cat_path, cands->tags[i], file_path, hfile);
        if (st == ERROR_SUCCESS) {
            du_free(cands);
            return ERROR_SUCCESS;
        }
        last_err = (DWORD)st;
    }

    du_free(cands);
    return last_err ? last_err : (DWORD)TRUST_E_NOSIGNATURE;
}

static DWORD du_verify_pe_embedded_if_present(const WCHAR *path, HANDLE hfile)
{
    LONG st = du_wvt_file(path, hfile);
    if (st == ERROR_SUCCESS || st == TRUST_E_NOSIGNATURE)
        return ERROR_SUCCESS;
    return (DWORD)st;
}

static DWORD du_verify_inf_trust(const WCHAR *inf_path, WCHAR *cat_out, DWORD cat_cap)
{
    SP_INF_SIGNER_INFO_W *signer = (SP_INF_SIGNER_INFO_W *)du_alloc(sizeof(*signer));
    DWORD err;
    BOOL ok;

    if (!signer)
        return ERROR_OUTOFMEMORY;

    signer->cbSize = sizeof(*signer);
    ok = SetupVerifyInfFileW(inf_path, NULL, signer);
    err = ok ? ERROR_SUCCESS : GetLastError();

    /* Accept ONLY WHQL/inbox trust (TRUE) or already-trusted Authenticode publisher. */
    if (!ok && err != ERROR_AUTHENTICODE_TRUSTED_PUBLISHER) {
        du_free(signer);
        return err ? err : (DWORD)TRUST_E_NOSIGNATURE;
    }

    if (signer->CatalogFile[0] == L'\0' ||
        !du_wcscpy_s(cat_out, cat_cap, signer->CatalogFile)) {
        du_free(signer);
        return (DWORD)TRUST_E_NOSIGNATURE;
    }

    du_free(signer);
    return ERROR_SUCCESS;
}

/* =========================================================================
 * PnP Display adapter inspection (PCI\VEN_1234&DEV_1111 + Glass7 G7VBE)
 * ========================================================================= */

typedef struct {
    DWORD dev_count;
    BOOL  is_g7vbe;
    BOOL  started;
    BOOL  reboot_pending;
    DWORD problem;
    DWORD svc_state;
    DU_VER ver;
    WCHAR primary_hwid[128];
    WCHAR inf_name[MAX_PATH];
} DU_ADAPTER;

static BOOL du_multisz_has_target_hwid(const WCHAR *buf, DWORD wchars,
                                       BOOL allow_prefix, WCHAR *first_match,
                                       DWORD first_cap)
{
    DWORD pos = 0u;
    BOOL found = FALSE;

    while (pos < wchars && buf[pos] != L'\0') {
        const WCHAR *item = buf + pos;
        DWORD len = 0u;
        while (pos + len < wchars && item[len] != L'\0')
            len++;
        if (pos + len >= wchars)
            break;

        if (du_wcsieq(item, k_target_hwid) ||
            (allow_prefix && du_wcsiprefix(item, k_target_hwid_pfx))) {
            if (!found && first_match && first_cap > 0u)
                (void)du_wcscpy_s(first_match, first_cap, item);
            found = TRUE;
        }
        pos += len + 1u;
    }
    return found;
}

static BOOL du_multisz_contains_ci(const WCHAR *buf, DWORD wchars, const WCHAR *needle)
{
    DWORD pos = 0u;
    while (pos < wchars && buf[pos] != L'\0') {
        const WCHAR *item = buf + pos;
        DWORD len = 0u;
        while (pos + len < wchars && item[len] != L'\0')
            len++;
        if (pos + len >= wchars)
            break;
        if (du_wcsieq(item, needle))
            return TRUE;
        pos += len + 1u;
    }
    return FALSE;
}

static BOOL du_is_safe_inf_filename(const WCHAR *name)
{
    DWORD len = du_wcslen(name);
    if (len < 5u || len >= MAX_PATH)
        return FALSE;
    for (DWORD i = 0u; i < len; i++) {
        WCHAR c = name[i];
        if (c == L'\\' || c == L'/' || c == L':' || c < L' ')
            return FALSE;
        if (c == L'.' && i + 1u < len && name[i + 1u] == L'.')
            return FALSE;
    }
    return du_wcsieq(name + len - 4u, L".inf");
}

static BOOL du_read_reg_sz(HKEY key, const WCHAR *name, WCHAR *out, DWORD out_chars)
{
    DWORD type = 0u;
    DWORD cb = out_chars * (DWORD)sizeof(WCHAR);
    if (RegQueryValueExW(key, name, NULL, &type, (BYTE *)out, &cb) != ERROR_SUCCESS)
        return FALSE;
    if (type != REG_SZ || cb < sizeof(WCHAR) || (cb & 1u) != 0u)
        return FALSE;
    out[(cb / sizeof(WCHAR)) - 1u] = L'\0';
    return out[0] != L'\0';
}

static DWORD du_query_g7vbe_service(void)
{
    SC_HANDLE scm;
    SC_HANDLE svc;
    SERVICE_STATUS ss;
    DWORD state = 0u;

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm)
        return 0u;
    svc = OpenServiceW(scm, k_expected_service, SERVICE_QUERY_STATUS);
    if (svc) {
        du_zero(&ss, sizeof(ss));
        if (QueryServiceStatus(svc, &ss))
            state = ss.dwCurrentState;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return state;
}

static void du_query_display_mode(DWORD *w, DWORD *h, DWORD *bpp)
{
    DEVMODEW *dm = (DEVMODEW *)du_alloc(sizeof(*dm));
    *w = 0u;
    *h = 0u;
    *bpp = 0u;
    if (!dm)
        return;
    dm->dmSize = sizeof(*dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, dm)) {
        *w = dm->dmPelsWidth;
        *h = dm->dmPelsHeight;
        *bpp = dm->dmBitsPerPel;
    }
    du_free(dm);
}

static DWORD du_probe_adapter(DU_ADAPTER *ad)
{
    HDEVINFO set;
    SP_DEVINFO_DATA dev;
    WCHAR *prop_buf;
    WCHAR *reg_buf;
    DWORD idx = 0u;
    DWORD err = ERROR_SUCCESS;

    du_zero(ad, sizeof(*ad));
    ad->svc_state = du_query_g7vbe_service();

    prop_buf = (WCHAR *)du_alloc(2048u * sizeof(WCHAR));
    reg_buf  = (WCHAR *)du_alloc(512u * sizeof(WCHAR));
    if (!prop_buf || !reg_buf) {
        du_free(reg_buf);
        du_free(prop_buf);
        return ERROR_OUTOFMEMORY;
    }

    set = SetupDiGetClassDevsW(&k_guid_devclass_display, L"PCI", NULL, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        du_free(reg_buf);
        du_free(prop_buf);
        return err ? err : ERROR_NO_SUCH_DEVINST;
    }

    du_zero(&dev, sizeof(dev));
    dev.cbSize = sizeof(dev);

    while (SetupDiEnumDeviceInfo(set, idx++, &dev)) {
        DWORD rtype = 0u, rbytes = 0u;
        BOOL match_hw = FALSE, match_compat = FALSE;
        WCHAR matched_id[128];

        matched_id[0] = L'\0';
        du_zero(prop_buf, 2048u * sizeof(WCHAR));
        if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, &rtype,
                                              (BYTE *)prop_buf,
                                              (2048u - 2u) * (DWORD)sizeof(WCHAR),
                                              &rbytes) &&
            rtype == REG_MULTI_SZ && rbytes >= sizeof(WCHAR)) {
            match_hw = du_multisz_has_target_hwid(prop_buf, rbytes / (DWORD)sizeof(WCHAR),
                                                  TRUE, matched_id, 128u);
        }

        if (!match_hw) {
            du_zero(prop_buf, 2048u * sizeof(WCHAR));
            rbytes = 0u;
            if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_COMPATIBLEIDS, &rtype,
                                                  (BYTE *)prop_buf,
                                                  (2048u - 2u) * (DWORD)sizeof(WCHAR),
                                                  &rbytes) &&
                rtype == REG_MULTI_SZ && rbytes >= sizeof(WCHAR)) {
                match_compat = du_multisz_has_target_hwid(prop_buf, rbytes / (DWORD)sizeof(WCHAR),
                                                          FALSE, NULL, 0u);
            }
        }

        if (!match_hw && !match_compat)
            continue;

        ad->dev_count++;
        if (ad->dev_count > 1u)
            continue;

        if (matched_id[0] != L'\0')
            (void)du_wcscpy_s(ad->primary_hwid, 128u, matched_id);

        ULONG dn_status = 0u, dn_problem = 0u;
        if (CM_Get_DevNode_Status(&dn_status, &dn_problem, dev.DevInst, 0u) == CR_SUCCESS) {
            ad->started = ((dn_status & DN_STARTED) != 0u);
            ad->reboot_pending = ((dn_status & DN_NEED_RESTART) != 0u);
            ad->problem = ((dn_status & DN_HAS_PROBLEM) != 0u) ? (DWORD)dn_problem : 0u;
        } else {
            ad->problem = 0xFFFFFFFFu;
        }

        BOOL svc_ok = FALSE;
        du_zero(prop_buf, 256u * sizeof(WCHAR));
        rbytes = 0u;
        if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_SERVICE, &rtype,
                                              (BYTE *)prop_buf,
                                              255u * (DWORD)sizeof(WCHAR), &rbytes) &&
            rtype == REG_SZ) {
            svc_ok = du_wcsieq(prop_buf, k_expected_service);
        }

        HKEY drv_key = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0u,
                                            DIREG_DRV, KEY_READ);
        if (drv_key != INVALID_HANDLE_VALUE) {
            BOOL prov_ok = FALSE, mid_ok = FALSE, disp_ok = FALSE, inf_ok = FALSE;
            DWORD cb = 0u;

            if (du_read_reg_sz(drv_key, L"ProviderName", reg_buf, 512u))
                prov_ok = du_wcsieq(reg_buf, k_expected_provider);

            if (du_read_reg_sz(drv_key, L"MatchingDeviceId", reg_buf, 512u))
                mid_ok = du_wcsieq(reg_buf, k_target_hwid);

            if (du_read_reg_sz(drv_key, L"InfPath", reg_buf, 512u) &&
                du_is_safe_inf_filename(reg_buf)) {
                inf_ok = du_wcscpy_s(ad->inf_name, MAX_PATH, reg_buf);
            }

            if (du_read_reg_sz(drv_key, L"DriverVersion", reg_buf, 512u))
                (void)du_parse_version(reg_buf, &ad->ver);

            du_zero(prop_buf, 512u * sizeof(WCHAR));
            cb = 510u * (DWORD)sizeof(WCHAR);
            rtype = 0u;
            /* XDDM writes Glass7.SoftwareSettings under the adapter's Settings key. */
            if (RegGetValueW(drv_key, L"Settings", L"InstalledDisplayDrivers",
                             RRF_RT_REG_MULTI_SZ | RRF_RT_REG_SZ, &rtype,
                             prop_buf, &cb) == ERROR_SUCCESS &&
                cb >= sizeof(WCHAR) && (cb & 1u) == 0u) {
                if (rtype == REG_MULTI_SZ)
                    disp_ok = du_multisz_contains_ci(prop_buf, cb / (DWORD)sizeof(WCHAR),
                                                     k_expected_disp);
                else if (rtype == REG_SZ) {
                    prop_buf[(cb / sizeof(WCHAR)) - 1u] = L'\0';
                    disp_ok = du_wcsieq(prop_buf, k_expected_disp);
                }
            }

            RegCloseKey(drv_key);
            if (svc_ok && prov_ok && mid_ok && disp_ok && inf_ok)
                ad->is_g7vbe = TRUE;
        }
    }

    SetupDiDestroyDeviceInfoList(set);
    du_free(reg_buf);
    du_free(prop_buf);
    return err;
}

/* =========================================================================
 * Installed package trust validation (INF + catalog + g7vbe.sys + g7disp.dll)
 * ========================================================================= */

typedef struct {
    WCHAR win_dir[MAX_PATH];
    WCHAR sys_dir[MAX_PATH];
    WCHAR inf_path[DU_PATH_CAP];
    WCHAR cat_path[DU_PATH_CAP];
    WCHAR sys_path[DU_PATH_CAP];
    WCHAR dll_path[DU_PATH_CAP];
} DU_INST_PATHS;

static DWORD du_validate_installed_package(const WCHAR *inf_name)
{
    DU_INST_PATHS *p;
    HANDLE h_inf = INVALID_HANDLE_VALUE;
    HANDLE h_cat = INVALID_HANDLE_VALUE;
    HANDLE h_sys = INVALID_HANDLE_VALUE;
    HANDLE h_dll = INVALID_HANDLE_VALUE;
    DWORD err;
    LONG st;

    if (!du_is_safe_inf_filename(inf_name))
        return ERROR_INVALID_DATA;

    p = (DU_INST_PATHS *)du_alloc(sizeof(*p));
    if (!p)
        return ERROR_OUTOFMEMORY;

    if (!GetSystemWindowsDirectoryW(p->win_dir, MAX_PATH) ||
        !GetSystemDirectoryW(p->sys_dir, MAX_PATH)) {
        err = GetLastError();
        du_free(p);
        return err ? err : ERROR_PATH_NOT_FOUND;
    }

    if (!du_join_path(p->inf_path, DU_PATH_CAP, p->win_dir, L"INF\\") ||
        !du_wcscat_s(p->inf_path, DU_PATH_CAP, inf_name) ||
        !du_join_path(p->sys_path, DU_PATH_CAP, p->sys_dir, L"drivers\\g7vbe.sys") ||
        !du_join_path(p->dll_path, DU_PATH_CAP, p->sys_dir, L"g7disp.dll")) {
        du_free(p);
        return ERROR_FILENAME_EXCED_RANGE;
    }

    err = du_open_safe_file(p->inf_path, FALSE, &h_inf);
    if (err != ERROR_SUCCESS)
        goto out;
    err = du_open_safe_file(p->sys_path, FALSE, &h_sys);
    if (err != ERROR_SUCCESS)
        goto out;
    err = du_open_safe_file(p->dll_path, FALSE, &h_dll);
    if (err != ERROR_SUCCESS)
        goto out;

    /* Verify installed OEM INF via SetupAPI (WHQL or TrustedPublisher only). */
    err = du_verify_inf_trust(p->inf_path, p->cat_path, DU_PATH_CAP);
    if (err != ERROR_SUCCESS)
        goto out;

    err = du_open_safe_file(p->cat_path, FALSE, &h_cat);
    if (err != ERROR_SUCCESS)
        goto out;

    st = du_wvt_file(p->cat_path, h_cat);
    if (st != ERROR_SUCCESS) {
        err = (DWORD)st;
        goto out;
    }

    err = du_verify_file_in_catalog(p->cat_path, p->inf_path, k_inf_name, h_inf);
    if (err != ERROR_SUCCESS)
        goto out;

    err = du_verify_file_in_catalog(p->cat_path, p->sys_path, k_sys_name, h_sys);
    if (err != ERROR_SUCCESS)
        goto out;
    err = du_verify_pe_embedded_if_present(p->sys_path, h_sys);
    if (err != ERROR_SUCCESS)
        goto out;

    err = du_verify_file_in_catalog(p->cat_path, p->dll_path, k_dll_name, h_dll);
    if (err != ERROR_SUCCESS)
        goto out;
    err = du_verify_pe_embedded_if_present(p->dll_path, h_dll);

out:
    if (h_dll != INVALID_HANDLE_VALUE) CloseHandle(h_dll);
    if (h_sys != INVALID_HANDLE_VALUE) CloseHandle(h_sys);
    if (h_cat != INVALID_HANDLE_VALUE) CloseHandle(h_cat);
    if (h_inf != INVALID_HANDLE_VALUE) CloseHandle(h_inf);
    du_free(p);
    return err;
}

/* =========================================================================
 * Staged g7vbe.inf scope validation (PCI\VEN_1234&DEV_1111 + Glass7 G7VBE)
 * ========================================================================= */

typedef struct {
    WCHAR val[256];
    WCHAR base_models[128];
    WCHAR models_sec[160];
    WCHAR inst_sec[128];
    WCHAR svc_sec[160];
    WCHAR key[128];
} DU_INF_WORK;

static BOOL du_inf_get_field(PINFCONTEXT ctx, DWORD idx, WCHAR *out, DWORD cap)
{
    out[0] = L'\0';
    return SetupGetStringFieldW(ctx, idx, out, cap, NULL) && out[0] != L'\0';
}

static BOOL du_wcsisuffix(const WCHAR *s, const WCHAR *sfx)
{
    DWORD slen = du_wcslen(s);
    DWORD xlen = du_wcslen(sfx);
    if (slen < xlen)
        return FALSE;
    return du_wcsieq(s + (slen - xlen), sfx);
}

static BOOL du_inf_check_services(HINF inf, const WCHAR *inst_sec, DU_INF_WORK *w)
{
    static const WCHAR *const k_suffixes[5] = {
        L".NTamd64.6.1.Services", L".NTamd64.6.0.Services",
        L".NTamd64.Services", L".NT.Services", L".Services"
    };
    INFCONTEXT ctx;
    BOOL found_sec = FALSE;
    DWORD add_count = 0u;

    for (unsigned i = 0u; i < 5u; i++) {
        if (!du_wcscpy_s(w->svc_sec, 160u, inst_sec) ||
            !du_wcscat_s(w->svc_sec, 160u, k_suffixes[i]))
            return FALSE;
        if (SetupFindFirstLineW(inf, w->svc_sec, NULL, &ctx)) {
            found_sec = TRUE;
            break;
        }
    }
    if (!found_sec)
        return FALSE;

    do {
        if (!du_inf_get_field(&ctx, 0u, w->key, 128u))
            return FALSE;
        if (du_wcsieq(w->key, L"AddService")) {
            INFCONTEXT sctx;
            if (!du_inf_get_field(&ctx, 1u, w->val, 256u) ||
                !du_wcsieq(w->val, k_expected_service))
                return FALSE;
            if (!du_inf_get_field(&ctx, 3u, w->key, 128u))
                return FALSE;
            if (!SetupFindFirstLineW(inf, w->key, L"ServiceBinary", &sctx) ||
                !du_inf_get_field(&sctx, 1u, w->val, 256u) ||
                !du_wcsisuffix(w->val, L"\\g7vbe.sys"))
                return FALSE;
            add_count++;
        } else if (du_wcsieq(w->key, L"DelService") ||
                   du_wcsieq(w->key, L"Include") ||
                   du_wcsieq(w->key, L"Needs")) {
            return FALSE;
        }
    } while (SetupFindNextLine(&ctx, &ctx));

    return add_count > 0u;
}

static BOOL du_inf_check_source_files_sec(HINF inf, const WCHAR *sec, DU_INF_WORK *w,
                                          BOOL *saw_sys, BOOL *saw_dll)
{
    INFCONTEXT ctx;
    if (!SetupFindFirstLineW(inf, sec, NULL, &ctx))
        return TRUE;

    do {
        if (!du_inf_get_field(&ctx, 0u, w->val, 256u))
            return FALSE;
        if (du_wcsieq(w->val, k_sys_name))
            *saw_sys = TRUE;
        else if (du_wcsieq(w->val, k_dll_name))
            *saw_dll = TRUE;
        else
            return FALSE;
    } while (SetupFindNextLine(&ctx, &ctx));

    return TRUE;
}

static DWORD du_validate_staged_inf(const WCHAR *inf_path)
{
    HINF inf;
    DU_INF_WORK *w;
    INFCONTEXT ctx;
    DU_VER ver;
    DWORD err = ERROR_INVALID_DATA;
    DWORD fcnt;
    int best_rank = 0;
    BOOL saw_cat = FALSE, saw_sys = FALSE, saw_dll = FALSE;
    DWORD model_count = 0u;

    w = (DU_INF_WORK *)du_alloc(sizeof(*w));
    if (!w)
        return ERROR_OUTOFMEMORY;

    inf = SetupOpenInfFileW(inf_path, NULL, INF_STYLE_WIN4, NULL);
    if (inf == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        du_free(w);
        return err ? err : ERROR_INVALID_DATA;
    }

    /* [Version] invariants */
    if (!SetupFindFirstLineW(inf, L"Version", L"Signature", &ctx) ||
        !du_inf_get_field(&ctx, 1u, w->val, 256u) ||
        !du_wcsieq(w->val, k_expected_sig))
        goto out;
    if (!SetupFindFirstLineW(inf, L"Version", L"Class", &ctx) ||
        !du_inf_get_field(&ctx, 1u, w->val, 256u) ||
        !du_wcsieq(w->val, k_expected_class))
        goto out;
    if (!SetupFindFirstLineW(inf, L"Version", L"ClassGuid", &ctx) ||
        !du_inf_get_field(&ctx, 1u, w->val, 256u) ||
        !du_wcsieq(w->val, k_expected_clsg))
        goto out;
    if (!SetupFindFirstLineW(inf, L"Version", L"Provider", &ctx) ||
        !du_inf_get_field(&ctx, 1u, w->val, 256u) ||
        !du_wcsieq(w->val, k_expected_provider))
        goto out;
    if (!SetupFindFirstLineW(inf, L"Version", L"DriverVer", &ctx) ||
        !du_inf_get_field(&ctx, 2u, w->val, 256u) ||
        !du_parse_version(w->val, &ver))
        goto out;

    if (SetupFindFirstLineW(inf, L"Version", L"CatalogFile", &ctx)) {
        if (!du_inf_get_field(&ctx, 1u, w->val, 256u) || !du_wcsieq(w->val, k_cat_name))
            goto out;
        saw_cat = TRUE;
    }
    if (SetupFindFirstLineW(inf, L"Version", L"CatalogFile.NTamd64", &ctx)) {
        if (!du_inf_get_field(&ctx, 1u, w->val, 256u) || !du_wcsieq(w->val, k_cat_name))
            goto out;
        saw_cat = TRUE;
    }
    if (!saw_cat)
        goto out;

    /* [Manufacturer]: single Glass7 manufacturer, pick Win7 x64 target section */
    if (!SetupFindFirstLineW(inf, L"Manufacturer", NULL, &ctx))
        goto out;
    if (!du_inf_get_field(&ctx, 0u, w->val, 256u) || !du_wcsieq(w->val, k_expected_provider))
        goto out;
    if (!du_inf_get_field(&ctx, 1u, w->base_models, 128u))
        goto out;

    fcnt = SetupGetFieldCount(&ctx);
    if (fcnt <= 1u) {
        best_rank = 1;
        if (!du_wcscpy_s(w->models_sec, 160u, w->base_models))
            goto out;
    } else {
        for (DWORD i = 2u; i <= fcnt; i++) {
            int rank = 0;
            if (!du_inf_get_field(&ctx, i, w->val, 256u))
                goto out;
            if (du_wcsieq(w->val, L"NTamd64.6.1"))
                rank = 4;
            else if (du_wcsieq(w->val, L"NTamd64.6.0"))
                rank = 3;
            else if (du_wcsieq(w->val, L"NTamd64"))
                rank = 2;
            if (rank > best_rank) {
                best_rank = rank;
                if (!du_wcscpy_s(w->models_sec, 160u, w->base_models) ||
                    !du_wcscat_s(w->models_sec, 160u, L".") ||
                    !du_wcscat_s(w->models_sec, 160u, w->val))
                    goto out;
            }
        }
    }
    /* Reject multiple manufacturer lines. */
    if (SetupFindNextLine(&ctx, &ctx) || best_rank == 0)
        goto out;

    /* Every model entry must target ONLY PCI\VEN_1234&DEV_1111 and G7VBE service. */
    if (!SetupFindFirstLineW(inf, w->models_sec, NULL, &ctx))
        goto out;
    do {
        INFCONTEXT sub_ctx;
        static const WCHAR *const k_inst_sfx[5] = {
            L"", L".NT", L".NTamd64", L".NTamd64.6.0", L".NTamd64.6.1"
        };
        if (SetupGetFieldCount(&ctx) != 2u)
            goto out;
        if (!du_inf_get_field(&ctx, 1u, w->inst_sec, 128u))
            goto out;
        if (!du_inf_get_field(&ctx, 2u, w->val, 256u) || !du_wcsieq(w->val, k_target_hwid))
            goto out;
        for (unsigned s = 0u; s < 5u; s++) {
            if (!du_wcscpy_s(w->svc_sec, 160u, w->inst_sec) ||
                !du_wcscat_s(w->svc_sec, 160u, k_inst_sfx[s]))
                goto out;
            if (SetupFindFirstLineW(inf, w->svc_sec, L"Include", &sub_ctx) ||
                SetupFindFirstLineW(inf, w->svc_sec, L"Needs", &sub_ctx))
                goto out;
        }
        if (!du_inf_check_services(inf, w->inst_sec, w))
            goto out;
        model_count++;
    } while (SetupFindNextLine(&ctx, &ctx));

    if (model_count == 0u)
        goto out;

    /* [SourceDisksFiles] must contain exactly g7vbe.sys and g7disp.dll. */
    if (!du_inf_check_source_files_sec(inf, L"SourceDisksFiles", w, &saw_sys, &saw_dll) ||
        !du_inf_check_source_files_sec(inf, L"SourceDisksFiles.amd64", w, &saw_sys, &saw_dll))
        goto out;
    if (!saw_sys || !saw_dll)
        goto out;

    err = ERROR_SUCCESS;

out:
    SetupCloseInfFile(inf);
    du_free(w);
    return err;
}

/* =========================================================================
 * Public API: display_status(char *out)
 * ========================================================================= */

void display_status(char *out)
{
    DU_OUT fmt;
    DU_ADAPTER *ad;
    DWORD stage = DISPLAY_STAGE_OK;
    DWORD err = ERROR_SUCCESS;
    DWORD w = 0u, h = 0u, bpp = 0u;
    BOOL inst_sig = FALSE;
    BOOL staged = FALSE;
    BOOL healthy = FALSE;

    if (!out)
        return;

    du_out_init(&fmt, out);
    ad = (DU_ADAPTER *)du_alloc(sizeof(*ad));
    if (!ad) {
        du_out_kv(&fmt, "ok", 0u);
        du_out_kv(&fmt, "stage", DISPLAY_STAGE_OS);
        du_out_kv(&fmt, "err", ERROR_OUTOFMEMORY);
        return;
    }

    err = du_check_win7_x64();
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_OS;
        goto emit;
    }

    du_query_display_mode(&w, &h, &bpp);
    staged = du_staged_files_present();

    err = du_probe_adapter(ad);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_DEVICE;
        goto emit;
    }

    if (ad->dev_count == 0u) {
        stage = DISPLAY_STAGE_DEVICE;
        err = ERROR_NO_SUCH_DEVINST;
        goto emit;
    }
    if (ad->dev_count > 1u) {
        stage = DISPLAY_STAGE_DEVICE;
        err = ERROR_INVALID_DATA;
        goto emit;
    }
    if (!ad->is_g7vbe) {
        stage = DISPLAY_STAGE_DRIVER;
        err = ERROR_BAD_DRIVER;
        goto emit;
    }

    err = du_validate_installed_package(ad->inf_name);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_INST_SIG;
        goto emit;
    }
    inst_sig = TRUE;

    if (ad->reboot_pending || ad->problem == CM_PROB_NEED_RESTART) {
        stage = DISPLAY_STAGE_POST;
        err = ERROR_SUCCESS_REBOOT_REQUIRED;
    } else if (!ad->started || ad->problem != 0u || ad->svc_state != SERVICE_RUNNING) {
        stage = DISPLAY_STAGE_POST;
        err = ad->problem ? ad->problem : ERROR_GEN_FAILURE;
    } else {
        healthy = TRUE;
    }

emit:
    du_out_kv(&fmt, "ok", healthy ? 1u : 0u);
    du_out_kv(&fmt, "stage", du_clamp(stage, 99u));
    du_out_kv(&fmt, "err", err);
    du_out_kv(&fmt, "dev", du_clamp(ad->dev_count, 99u));
    du_out_kv(&fmt, "g7", ad->is_g7vbe ? 1u : 0u);
    du_out_kv(&fmt, "run", ad->started ? 1u : 0u);
    du_out_kv(&fmt, "prob", ad->problem);
    du_out_kv(&fmt, "reb", ad->reboot_pending ? 1u : 0u);
    du_out_kv(&fmt, "svc", du_clamp(ad->svc_state, 99u));
    du_out_kv(&fmt, "isig", inst_sig ? 1u : 0u);
    du_out_kv(&fmt, "v1", ad->ver.v[0]);
    du_out_kv(&fmt, "v2", ad->ver.v[1]);
    du_out_kv(&fmt, "v3", ad->ver.v[2]);
    du_out_kv(&fmt, "v4", ad->ver.v[3]);
    du_out_kv(&fmt, "w", du_clamp(w, 65535u));
    du_out_kv(&fmt, "h", du_clamp(h, 65535u));
    du_out_kv(&fmt, "bpp", du_clamp(bpp, 255u));
    du_out_kv(&fmt, "stg", staged ? 1u : 0u);
    du_free(ad);
}

/* =========================================================================
 * Public API: display_update(char *out)
 * ========================================================================= */

void display_update(char *out)
{
    DU_OUT fmt;
    DU_ADAPTER *ad;
    WCHAR *verified_cat = NULL;
    HANDLE h_inf = INVALID_HANDLE_VALUE;
    HANDLE h_cat = INVALID_HANDLE_VALUE;
    HANDLE h_sys = INVALID_HANDLE_VALUE;
    HANDLE h_dll = INVALID_HANDLE_VALUE;
    DWORD stage = DISPLAY_STAGE_OK;
    DWORD err = ERROR_SUCCESS;
    BOOL inst_sig = FALSE;
    BOOL stage_sig = FALSE;
    BOOL reboot_req = FALSE;
    BOOL ok = FALSE;
    LONG st;

    if (!out)
        return;

    du_out_init(&fmt, out);
    ad = (DU_ADAPTER *)du_alloc(sizeof(*ad));
    if (!ad) {
        du_out_kv(&fmt, "ok", 0u);
        du_out_kv(&fmt, "stage", DISPLAY_STAGE_OS);
        du_out_kv(&fmt, "err", ERROR_OUTOFMEMORY);
        return;
    }

    /* 1. Windows 7 x64 only */
    err = du_check_win7_x64();
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_OS;
        goto emit;
    }

    /* 2. Administrator privileges required */
    err = du_check_admin();
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_ADMIN;
        goto emit;
    }

    /* 3. Locate single present PCI\VEN_1234&DEV_1111 previously installed as Glass7 G7VBE */
    err = du_probe_adapter(ad);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_DEVICE;
        goto emit;
    }
    if (ad->dev_count == 0u) {
        stage = DISPLAY_STAGE_DEVICE;
        err = ERROR_NO_SUCH_DEVINST;
        goto emit;
    }
    if (ad->dev_count > 1u) {
        stage = DISPLAY_STAGE_DEVICE;
        err = ERROR_INVALID_DATA;
        goto emit;
    }
    if (!ad->is_g7vbe) {
        stage = DISPLAY_STAGE_DRIVER;
        err = ERROR_BAD_DRIVER;
        goto emit;
    }

    /* 4. Validate Windows catalog & signatures of currently installed package and files */
    err = du_validate_installed_package(ad->inf_name);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_INST_SIG;
        goto emit;
    }
    inst_sig = TRUE;

    /* 5. Validate fixed staging directory, admin ACLs, no reparse points, and open 4 files */
    err = du_check_safe_dir(k_progfiles_dir, FALSE);
    if (err == ERROR_SUCCESS)
        err = du_check_safe_dir(k_parent_dir, TRUE);
    if (err == ERROR_SUCCESS)
        err = du_check_safe_dir(k_staged_dir, TRUE);
    if (err == ERROR_SUCCESS)
        err = du_open_safe_file(k_staged_inf, TRUE, &h_inf);
    if (err == ERROR_SUCCESS)
        err = du_open_safe_file(k_staged_cat, TRUE, &h_cat);
    if (err == ERROR_SUCCESS)
        err = du_open_safe_file(k_staged_sys, TRUE, &h_sys);
    if (err == ERROR_SUCCESS)
        err = du_open_safe_file(k_staged_dll, TRUE, &h_dll);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_STAGE_FS;
        goto emit;
    }

    /* 6. Validate staged g7vbe.inf is strictly Glass7 G7VBE for PCI\VEN_1234&DEV_1111 */
    err = du_validate_staged_inf(k_staged_inf);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_STAGE_INF;
        goto emit;
    }

    /* 7. Validate Windows catalog & signatures of all 4 staged files (no trust bypass) */
    verified_cat = (WCHAR *)du_alloc(DU_PATH_CAP * sizeof(WCHAR));
    if (!verified_cat) {
        stage = DISPLAY_STAGE_STAGE_SIG;
        err = ERROR_OUTOFMEMORY;
        goto emit;
    }

    st = du_wvt_file(k_staged_cat, h_cat);
    if (st != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_STAGE_SIG;
        err = (DWORD)st;
        goto emit;
    }

    err = du_verify_inf_trust(k_staged_inf, verified_cat, DU_PATH_CAP);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_STAGE_SIG;
        goto emit;
    }
    if (!du_wcsieq(verified_cat, k_staged_cat) &&
        !du_files_byte_equal(verified_cat, h_cat)) {
        stage = DISPLAY_STAGE_STAGE_SIG;
        err = (DWORD)TRUST_E_NOSIGNATURE;
        goto emit;
    }

    err = du_verify_file_in_catalog(k_staged_cat, k_staged_inf, k_inf_name, h_inf);
    if (err == ERROR_SUCCESS)
        err = du_verify_file_in_catalog(k_staged_cat, k_staged_sys, k_sys_name, h_sys);
    if (err == ERROR_SUCCESS)
        err = du_verify_pe_embedded_if_present(k_staged_sys, h_sys);
    if (err == ERROR_SUCCESS)
        err = du_verify_file_in_catalog(k_staged_cat, k_staged_dll, k_dll_name, h_dll);
    if (err == ERROR_SUCCESS)
        err = du_verify_pe_embedded_if_present(k_staged_dll, h_dll);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_STAGE_SIG;
        goto emit;
    }
    stage_sig = TRUE;

    /*
     * 8. Update via documented Windows PnP API.
     * Hold FILE_SHARE_READ locks across the call so staged files cannot be
     * modified or deleted between validation and PnP import.
     * Use ONLY INSTALLFLAG_NONINTERACTIVE (never INSTALLFLAG_FORCE, no UI,
     * no trust prompts, no automatic restart).
     */
    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, k_target_hwid, k_staged_inf,
                                            INSTALLFLAG_NONINTERACTIVE, &reboot_req)) {
        err = GetLastError();
        if (err == ERROR_NO_SUCH_DEVINST &&
            du_wcsiprefix(ad->primary_hwid, k_target_hwid_pfx)) {
            reboot_req = FALSE;
            if (UpdateDriverForPlugAndPlayDevicesW(NULL, ad->primary_hwid, k_staged_inf,
                                                   INSTALLFLAG_NONINTERACTIVE, &reboot_req)) {
                err = ERROR_SUCCESS;
            } else {
                err = GetLastError();
            }
        }
        if (err != ERROR_SUCCESS) {
            stage = DISPLAY_STAGE_UPDATE;
            goto emit;
        }
    }

    /* Release read locks before post-update probe. */
    CloseHandle(h_dll); h_dll = INVALID_HANDLE_VALUE;
    CloseHandle(h_sys); h_sys = INVALID_HANDLE_VALUE;
    CloseHandle(h_cat); h_cat = INVALID_HANDLE_VALUE;
    CloseHandle(h_inf); h_inf = INVALID_HANDLE_VALUE;

    /* 9. Re-probe adapter state after PnP update (never restart automatically). */
    err = du_probe_adapter(ad);
    if (err != ERROR_SUCCESS) {
        stage = DISPLAY_STAGE_POST;
        goto emit;
    }
    if (ad->reboot_pending || ad->problem == CM_PROB_NEED_RESTART)
        reboot_req = TRUE;

    if (ad->dev_count != 1u || !ad->is_g7vbe) {
        stage = DISPLAY_STAGE_POST;
        err = ERROR_BAD_DRIVER;
    } else if (!reboot_req && (!ad->started || ad->problem != 0u)) {
        stage = DISPLAY_STAGE_POST;
        err = ad->problem ? ad->problem : ERROR_GEN_FAILURE;
    } else {
        ok = TRUE;
        err = ERROR_SUCCESS;
    }

emit:
    if (h_dll != INVALID_HANDLE_VALUE) CloseHandle(h_dll);
    if (h_sys != INVALID_HANDLE_VALUE) CloseHandle(h_sys);
    if (h_cat != INVALID_HANDLE_VALUE) CloseHandle(h_cat);
    if (h_inf != INVALID_HANDLE_VALUE) CloseHandle(h_inf);
    du_free(verified_cat);

    du_out_kv(&fmt, "ok", ok ? 1u : 0u);
    du_out_kv(&fmt, "stage", du_clamp(stage, 99u));
    du_out_kv(&fmt, "err", err);
    du_out_kv(&fmt, "reb", reboot_req ? 1u : 0u);
    du_out_kv(&fmt, "isig", inst_sig ? 1u : 0u);
    du_out_kv(&fmt, "ssig", stage_sig ? 1u : 0u);
    du_out_kv(&fmt, "g7", ad->is_g7vbe ? 1u : 0u);
    du_out_kv(&fmt, "run", ad->started ? 1u : 0u);
    du_out_kv(&fmt, "prob", ad->problem);
    du_out_kv(&fmt, "svc", du_clamp(ad->svc_state, 99u));
    du_out_kv(&fmt, "v1", ad->ver.v[0]);
    du_out_kv(&fmt, "v2", ad->ver.v[1]);
    du_out_kv(&fmt, "v3", ad->ver.v[2]);
    du_out_kv(&fmt, "v4", ad->ver.v[3]);
    du_free(ad);
}
