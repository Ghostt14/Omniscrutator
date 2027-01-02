// Windows Credential Manager secret store backing `switchblade_mac_secret_op`.
// Uses CRED_TYPE_GENERIC with CRED_PERSIST_LOCAL_MACHINE (per-user DPAPI, never roams).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincred.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "switchblade_abi.h"

#define SB_SECRET_MAX_NAME 256u
#define SB_SECRET_MAX_VAL  4096u

static wchar_t *sb_secret_target_wide(
    const uint8_t *svc, uint64_t svc_len,
    const uint8_t *acct, uint64_t acct_len
) {
    if (!svc || svc_len == 0u || svc_len > SB_SECRET_MAX_NAME) return NULL;
    if (!acct || acct_len == 0u || acct_len > SB_SECRET_MAX_NAME) return NULL;
    if (memchr(svc, '\0', (size_t)svc_len) != NULL || memchr(acct, '\0', (size_t)acct_len) != NULL) {
        return NULL;
    }
    char joined[SB_SECRET_MAX_NAME * 2u + 2u];
    memcpy(joined, svc, (size_t)svc_len);
    joined[svc_len] = '/';
    memcpy(joined + svc_len + 1u, acct, (size_t)acct_len);
    size_t jlen = (size_t)svc_len + 1u + (size_t)acct_len;
    joined[jlen] = '\0';

    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, joined, (int)jlen, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) return NULL;
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, joined, (int)jlen, w, need);
    if (got != need) {
        free(w);
        return NULL;
    }
    w[need] = L'\0';
    return w;
}

int64_t switchblade_mac_secret_op(
    uint64_t op,
    const uint8_t *service, uint64_t service_len,
    const uint8_t *account, uint64_t account_len,
    const uint8_t *val, uint64_t val_len,
    uint8_t *out, uint64_t out_cap
) {
    wchar_t *target = sb_secret_target_wide(service, service_len, account, account_len);
    if (!target) return -1;

    if (op == SWITCHBLADE_SECRET_OP_GET) {
        PCREDENTIALW cred = NULL;
        BOOL ok = CredReadW(target, CRED_TYPE_GENERIC, 0u, &cred);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        free(target);
        if (!ok) return (err == ERROR_NOT_FOUND) ? 0 : -1;
        if (!cred) return -1;
        DWORD n = cred->CredentialBlobSize;
        int64_t rc = 0;
        if (n > 0u) {
            if (!cred->CredentialBlob) {
                rc = -1;
            } else if (!out || (uint64_t)n > out_cap) {
                rc = -2;
            } else {
                memcpy(out, cred->CredentialBlob, (size_t)n);
                rc = (int64_t)n;
            }
            if (cred->CredentialBlob) SecureZeroMemory(cred->CredentialBlob, (size_t)n);
        }
        CredFree(cred);
        return rc;
    }

    if (op == SWITCHBLADE_SECRET_OP_SET) {
        if (!val || val_len == 0u || val_len > SB_SECRET_MAX_VAL ||
            val_len > (uint64_t)CRED_MAX_CREDENTIAL_BLOB_SIZE) {
            free(target);
            return -1;
        }
        uint8_t *blob = (uint8_t *)malloc((size_t)val_len);
        if (!blob) {
            free(target);
            return -1;
        }
        memcpy(blob, val, (size_t)val_len);
        CREDENTIALW cred;
        memset(&cred, 0, sizeof(cred));
        cred.Type = CRED_TYPE_GENERIC;
        cred.TargetName = target;
        cred.Comment = L"Switchblade Clipboard Encryption Key";
        cred.CredentialBlobSize = (DWORD)val_len;
        cred.CredentialBlob = blob;
        cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
        cred.UserName = L"switchblade";
        BOOL ok = CredWriteW(&cred, 0u);
        SecureZeroMemory(blob, (size_t)val_len);
        free(blob);
        free(target);
        return ok ? 1 : -1;
    }

    free(target);
    return -1;
}