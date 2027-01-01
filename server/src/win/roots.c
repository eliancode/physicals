// Windows's list of trusted roots. A new installation holds a few of them and fetches the others the first time a
// certificate needs one, but only for programs that ask Windows to check a certificate. OpenSSL reads the list as it
// is.
#include "win/win.h"
#include <wincrypt.h>

bool px_fetch_root(const unsigned char *const *certs, const int *sizes, int count);

// Has Windows look at the chain a server sent (its own certificate first), which adds the root to the list when it is
// one Windows trusts. True when it does: then it is worth trying again. OpenSSL still decides whether the server is
// trusted.
bool px_fetch_root(const unsigned char *const *certs, const int *sizes, int count) {
    HCERTSTORE sent = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, nullptr);
    if (!sent) return false;
    PCCERT_CONTEXT leaf = nullptr;
    for (int i = 0; i < count; i++)
        CertAddEncodedCertificateToStore(sent, X509_ASN_ENCODING, certs[i], (DWORD)sizes[i], CERT_STORE_ADD_ALWAYS,
                                         i ? nullptr : &leaf);
    CERT_CHAIN_PARA para = {.cbSize = sizeof para};
    PCCERT_CHAIN_CONTEXT chain = nullptr;
    bool trusted = leaf && CertGetCertificateChain(nullptr, leaf, nullptr, sent, &para, 0, nullptr, &chain) &&
                   chain->TrustStatus.dwErrorStatus == CERT_TRUST_NO_ERROR;
    if (chain) CertFreeCertificateChain(chain);
    if (leaf) CertFreeCertificateContext(leaf);
    CertCloseStore(sent, 0);
    return trusted;
}
