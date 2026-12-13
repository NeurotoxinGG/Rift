#include "Rift/Lib/Natives/Support.h"

#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>

namespace Rift::Runtime {

// jdk.crypto.mscapi: the Windows certificate stores as key stores, and signing, verification and RSA ciphers with
// the keys in them, through CryptoAPI for legacy keys and CNG for the rest. A key is a pair of handles: a CryptoAPI
// provider and key, or a CNG key in the provider's place with no key handle.

namespace {

constexpr std::string_view KeyStore = "sun/security/mscapi/CKeyStore";

std::string ErrorText(DWORD code) {
    char* text = nullptr;
    DWORD n = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<char*>(&text), 0, nullptr);
    std::string s = n ? std::string(text, n) : std::format("Error {:#x}", u32(code));
    if (text)
        LocalFree(text);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == '.'))
        s.pop_back();
    return s;
}

u64 Fail(VmThread& t, std::string_view cls, DWORD code = GetLastError()) { return Throw(t, cls, ErrorText(code)); }

Array* Bytes(VmThread& t, const void* data, usize n) {
    Vm& vm = V(t);
    auto* a = static_cast<Array*>(vm.NewArray(t, vm.wk.byteArray, i32(n)));
    if (a && n)
        std::memcpy(a->Data(), data, n);
    return a;
}

std::vector<u8> ByteVector(Object* o, i32 length = -1) {
    auto* a = static_cast<Array*>(o);
    if (!a)
        return {};
    usize n = length < 0 ? usize(a->length) : std::min(usize(length), usize(a->length));
    return {a->Elements<u8>(), a->Elements<u8>() + n};
}

std::wstring Wide(VmThread& t, Object* s) {
    std::string u = Utf8(t, s);
    int n = MultiByteToWideChar(CP_UTF8, 0, u.data(), int(u.size()), nullptr, 0);
    std::wstring w(usize(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.data(), int(u.size()), w.data(), n);
    return w;
}

std::string Narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(usize(std::max(n, 1)) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Calls a Java method of the key store; the store object is a[0].
bool CallStore(VmThread& t, std::string_view name, std::string_view desc, std::initializer_list<u64> args) {
    Vm& vm = V(t);
    std::vector<u64> av(args);
    vm.Call(t, vm.Method(KeyStore, name, desc), av.data(), u32(av.size()));
    return !t.exception;
}

Object* NewCollection(VmThread& t) {
    Vm& vm = V(t);
    RClass* c = vm.Class("java/util/ArrayList");
    if (!vm.Initialize(t, c))
        return nullptr;
    RootScope roots(t);
    Object* list = roots(vm.New(t, c));
    if (!list)
        return nullptr;
    vm.Call(t, vm.Method("java/util/ArrayList", "<init>", "()V"), {Ret(list)});
    return t.exception ? nullptr : list;
}

HCERTSTORE OpenStore(VmThread& t, Object* name, i32 location) {
    std::wstring store = Wide(t, name);
    DWORD where = location == 1 ? CERT_SYSTEM_STORE_LOCAL_MACHINE : CERT_SYSTEM_STORE_CURRENT_USER;
    return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, where, store.c_str());
}

std::string Alias(PCCERT_CONTEXT cert) {
    DWORD size = 0;
    if (CertGetCertificateContextProperty(cert, CERT_FRIENDLY_NAME_PROP_ID, nullptr, &size) && size > sizeof(wchar_t)) {
        std::vector<wchar_t> name(size / sizeof(wchar_t) + 1, 0);
        if (CertGetCertificateContextProperty(cert, CERT_FRIENDLY_NAME_PROP_ID, name.data(), &size))
            return Narrow(name.data());
    }
    DWORD n = CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, nullptr, 0);
    std::vector<wchar_t> name(n + 1, 0);
    CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name.data(), n);
    return Narrow(name.data());
}

bool IsRsa(PCCERT_CONTEXT cert) {
    return std::strcmp(cert->pCertInfo->SubjectPublicKeyInfo.Algorithm.pszObjId, szOID_RSA_RSA) == 0;
}

// CKeyStore.loadKeysOrCertificateChains: each certificate of the store, as a chain with its key when the store
// holds one for it.
u64 LoadKeysOrChains(VmThread& t, const u64* a) {
    Object* self = ArgRef(a, 0);
    RootScope roots(t);
    roots(self);
    HCERTSTORE store = OpenStore(t, ArgRef(a, 1), ArgInt(a, 2));
    if (!store)
        return Fail(t, "java/security/KeyStoreException");
    PCCERT_CONTEXT cert = nullptr;
    while ((cert = CertEnumCertificatesInStore(store, cert))) {
        HCRYPTPROV_OR_NCRYPT_KEY_HANDLE key = 0;
        DWORD keySpec = 0;
        BOOL freeKey = FALSE;
        bool hasKey = CryptAcquireCertificatePrivateKey(cert, CRYPT_ACQUIRE_ALLOW_NCRYPT_KEY_FLAG | CRYPT_ACQUIRE_SILENT_FLAG,
                                                        nullptr, &key, &keySpec, &freeKey);
        Object* list = roots(NewCollection(t));
        if (!list)
            break;
        // The chain the certificate builds to, or the certificate alone.
        PCCERT_CHAIN_CONTEXT chain = nullptr;
        CERT_CHAIN_PARA para{};
        para.cbSize = sizeof(para);
        bool ok = true;
        if (CertGetCertificateChain(nullptr, cert, nullptr, nullptr, &para, 0, nullptr, &chain) && chain->cChain > 0) {
            const CERT_SIMPLE_CHAIN* simple = chain->rgpChain[0];
            for (DWORD i = 0; ok && i < simple->cElement; ++i) {
                PCCERT_CONTEXT c = simple->rgpElement[i]->pCertContext;
                Object* encoded = roots(Bytes(t, c->pbCertEncoded, c->cbCertEncoded));
                ok = encoded && CallStore(t, "generateCertificate", "([BLjava/util/Collection;)V",
                                          {Ret(self), Ret(encoded), Ret(list)});
            }
        } else {
            Object* encoded = roots(Bytes(t, cert->pbCertEncoded, cert->cbCertEncoded));
            ok = encoded && CallStore(t, "generateCertificate", "([BLjava/util/Collection;)V",
                                      {Ret(self), Ret(encoded), Ret(list)});
        }
        if (chain)
            CertFreeCertificateChain(chain);
        if (!ok)
            break;
        Object* alias = roots(Str(t, Alias(cert)));
        bool rsa = IsRsa(cert);
        if (!hasKey) {
            ok = CallStore(t, "generateCertificateChain", "(Ljava/lang/String;Ljava/util/Collection;)V",
                           {Ret(self), Ret(alias), Ret(list)});
        } else if (keySpec == CERT_NCRYPT_KEY_SPEC) {
            DWORD length = 0, size = 0;
            NCryptGetProperty(key, NCRYPT_LENGTH_PROPERTY, reinterpret_cast<PBYTE>(&length), sizeof(length), &size, 0);
            ok = CallStore(t, "generateKeyAndCertificateChain", "(ZLjava/lang/String;JJILjava/util/Collection;)V",
                           {Ret(self), u64(rsa), Ret(alias), u64(key), 0, u64(length), Ret(list)});
        } else {
            HCRYPTKEY userKey = 0;
            if (!CryptGetUserKey(HCRYPTPROV(key), keySpec, &userKey)) {
                ok = CallStore(t, "generateCertificateChain", "(Ljava/lang/String;Ljava/util/Collection;)V",
                               {Ret(self), Ret(alias), Ret(list)});
            } else {
                DWORD length = 0, size = sizeof(length);
                CryptGetKeyParam(userKey, KP_KEYLEN, reinterpret_cast<BYTE*>(&length), &size, 0);
                ok = CallStore(t, "generateKeyAndCertificateChain",
                               "(ZLjava/lang/String;JJILjava/util/Collection;)V",
                               {Ret(self), u64(true), Ret(alias), u64(key), u64(userKey), u64(length), Ret(list)});
            }
        }
        if (!ok) {
            CertFreeCertificateContext(cert);
            break;
        }
    }
    CertCloseStore(store, 0);
    return 0;
}


// The CryptoAPI provider, container and type of a key, to name it in a certificate's key property.
bool ProviderInfo(HCRYPTPROV prov, std::wstring& container, std::wstring& provider, DWORD& type) {
    auto param = [&](DWORD which, std::wstring& out) {
        DWORD size = 0;
        if (!CryptGetProvParam(prov, which, nullptr, &size, 0))
            return false;
        std::string s(size, '\0');
        if (!CryptGetProvParam(prov, which, reinterpret_cast<BYTE*>(s.data()), &size, 0))
            return false;
        s.resize(std::strlen(s.c_str()));
        out.assign(s.begin(), s.end());
        return true;
    };
    DWORD size = sizeof(type);
    return param(PP_CONTAINER, container) && param(PP_NAME, provider) &&
           CryptGetProvParam(prov, PP_PROVTYPE, reinterpret_cast<BYTE*>(&type), &size, 0);
}

// CKeyStore.storeCertificate: adds the certificate under the alias, with the key when it has one.
u64 StoreCertificate(VmThread& t, const u64* a) {
    HCERTSTORE store = OpenStore(t, ArgRef(a, 1), 0);
    if (!store)
        return Fail(t, "java/security/KeyStoreException");
    std::vector<u8> encoded = ByteVector(ArgRef(a, 3), ArgInt(a, 4));
    PCCERT_CONTEXT cert =
        CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, encoded.data(), DWORD(encoded.size()));
    if (!cert) {
        CertCloseStore(store, 0);
        return Fail(t, "java/security/cert/CertificateException");
    }
    std::wstring alias = Wide(t, ArgRef(a, 2));
    CRYPT_DATA_BLOB name{DWORD((alias.size() + 1) * sizeof(wchar_t)), reinterpret_cast<BYTE*>(alias.data())};
    bool ok = CertSetCertificateContextProperty(cert, CERT_FRIENDLY_NAME_PROP_ID, 0, &name);
    i64 prov = ArgLong(a, 5), key = ArgLong(a, 6);
    if (ok && prov && key) {
        std::wstring container, provider;
        DWORD type = 0, spec = AT_KEYEXCHANGE, size = sizeof(ALG_ID);
        ALG_ID alg = 0;
        if (CryptGetKeyParam(HCRYPTKEY(key), KP_ALGID, reinterpret_cast<BYTE*>(&alg), &size, 0) && alg == CALG_RSA_SIGN)
            spec = AT_SIGNATURE;
        if (ProviderInfo(HCRYPTPROV(prov), container, provider, type)) {
            CRYPT_KEY_PROV_INFO info{container.data(), provider.data(), type, 0, 0, nullptr, spec};
            ok = CertSetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, 0, &info);
        }
    } else if (ok && prov) {
        // A CNG key: the certificate refers to it by its handle.
        CERT_KEY_CONTEXT context{sizeof(context), {NCRYPT_KEY_HANDLE(prov)}, CERT_NCRYPT_KEY_SPEC};
        ok = CertSetCertificateContextProperty(cert, CERT_KEY_CONTEXT_PROP_ID, CERT_STORE_NO_CRYPT_RELEASE_FLAG, &context);
    }
    if (ok)
        ok = CertAddCertificateContextToStore(store, cert, CERT_STORE_ADD_REPLACE_EXISTING, nullptr);
    DWORD error = GetLastError();
    CertFreeCertificateContext(cert);
    CertCloseStore(store, 0);
    return ok ? 0 : Fail(t, "java/security/KeyStoreException", error);
}

// CKeyStore.removeCertificate: deletes the certificate with this encoding and alias.
u64 RemoveCertificate(VmThread& t, const u64* a) {
    HCERTSTORE store = OpenStore(t, ArgRef(a, 1), 0);
    if (!store)
        return Fail(t, "java/security/KeyStoreException");
    std::string alias = Utf8(t, ArgRef(a, 2));
    std::vector<u8> encoded = ByteVector(ArgRef(a, 3), ArgInt(a, 4));
    PCCERT_CONTEXT cert = nullptr;
    bool removed = false;
    while ((cert = CertEnumCertificatesInStore(store, cert))) {
        if (cert->cbCertEncoded != encoded.size() || std::memcmp(cert->pbCertEncoded, encoded.data(), encoded.size()) ||
            Alias(cert) != alias)
            continue;
        // Deleting frees the context the enumeration holds.
        removed = CertDeleteCertificateFromStore(CertDuplicateCertificateContext(cert));
        CertFreeCertificateContext(cert);
        break;
    }
    DWORD error = GetLastError();
    CertCloseStore(store, 0);
    return removed ? 0 : Fail(t, "java/security/KeyStoreException", error);
}

u64 DestroyKeyContainer(VmThread& t, const u64* a) {
    std::wstring name = Wide(t, ArgRef(a, 1));
    HCRYPTPROV prov;
    if (!CryptAcquireContextW(&prov, name.c_str(), nullptr, PROV_RSA_FULL, CRYPT_DELETEKEYSET))
        return Fail(t, "java/security/KeyStoreException");
    return 0;
}

u64 RemoveCngKey(VmThread& t, const u64* a) {
    SECURITY_STATUS s = NCryptDeleteKey(NCRYPT_KEY_HANDLE(ArgLong(a, 1)), 0);
    return s == ERROR_SUCCESS ? 0 : Fail(t, "java/security/KeyStoreException", DWORD(s));
}

// A big-endian unsigned integer as size little-endian bytes, the order CryptoAPI blobs keep numbers in.
void PutLittle(std::vector<u8>& out, Object* big, usize size) {
    std::vector<u8> b = ByteVector(big);
    usize at = out.size();
    out.resize(at + size, 0);
    for (usize i = 0; i < size && i < b.size(); ++i)
        out[at + i] = b[b.size() - 1 - i];
}

u32 Exponent(Object* big) {
    u32 e = 0;
    for (u8 b : ByteVector(big))
        e = e << 8 | b;
    return e;
}

// CKeyStore.generateRSAPrivateKeyBlob: the parts of an RSA private key as a PRIVATEKEYBLOB.
u64 PrivateKeyBlob(VmThread& t, const u64* a) {
    i32 bits = ArgInt(a, 1);
    usize bytes = usize(bits) / 8, half = bytes / 2;
    std::vector<u8> blob(sizeof(BLOBHEADER) + sizeof(RSAPUBKEY));
    auto* header = reinterpret_cast<BLOBHEADER*>(blob.data());
    *header = {PRIVATEKEYBLOB, CUR_BLOB_VERSION, 0, CALG_RSA_KEYX};
    auto* rsa = reinterpret_cast<RSAPUBKEY*>(blob.data() + sizeof(BLOBHEADER));
    *rsa = {0x32415352 /* RSA2 */, DWORD(bits), Exponent(ArgRef(a, 3))};
    PutLittle(blob, ArgRef(a, 2), bytes);  // modulus
    PutLittle(blob, ArgRef(a, 5), half);   // prime p
    PutLittle(blob, ArgRef(a, 6), half);   // prime q
    PutLittle(blob, ArgRef(a, 7), half);   // exponent p
    PutLittle(blob, ArgRef(a, 8), half);   // exponent q
    PutLittle(blob, ArgRef(a, 9), half);   // coefficient
    PutLittle(blob, ArgRef(a, 4), bytes);  // private exponent
    return Ret(Bytes(t, blob.data(), blob.size()));
}

Object* MakeKey(VmThread& t, std::string_view cls, std::string_view alg, i64 prov, i64 key, i32 length) {
    Vm& vm = V(t);
    if (!vm.Initialize(t, vm.Class(cls)))
        return nullptr;
    RootScope roots(t);
    Object* name = roots(Str(t, alg));
    std::string desc = std::format("(Ljava/lang/String;JJI)L{};", cls);
    u64 args[] = {Ret(name), u64(prov), u64(key), u64(length)};
    Object* r = reinterpret_cast<Object*>(vm.Call(t, vm.Method(cls, "of", desc), args, 4));
    return t.exception ? nullptr : r;
}

HCRYPTPROV OpenContainer(const std::wstring& name, DWORD type = PROV_RSA_FULL) {
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, name.c_str(), nullptr, type, 0) &&
        !CryptAcquireContextW(&prov, name.c_str(), nullptr, type, CRYPT_NEWKEYSET))
        return 0;
    return prov;
}

// CKeyStore.storePrivateKey: imports the key blob into the named container.
u64 StorePrivateKey(VmThread& t, const u64* a) {
    std::string alg = Utf8(t, ArgRef(a, 1));
    std::vector<u8> blob = ByteVector(ArgRef(a, 2));
    std::wstring container = Wide(t, ArgRef(a, 3));
    HCRYPTPROV prov = OpenContainer(container);
    if (!prov)
        return Fail(t, "java/security/KeyStoreException");
    HCRYPTKEY key;
    if (!CryptImportKey(prov, blob.data(), DWORD(blob.size()), 0, CRYPT_EXPORTABLE, &key)) {
        DWORD error = GetLastError();
        CryptReleaseContext(prov, 0);
        return Fail(t, "java/security/KeyStoreException", error);
    }
    return Ret(MakeKey(t, "sun/security/mscapi/CPrivateKey", alg, i64(prov), i64(key), ArgInt(a, 4)));
}

// CKey: releasing and describing handles.

u64 CleanUp(VmThread&, const u64* a) {
    i64 prov = ArgLong(a, 0), key = ArgLong(a, 1);
    if (!key && prov) {
        NCryptFreeObject(NCRYPT_HANDLE(prov));
        return 0;
    }
    if (key)
        CryptDestroyKey(HCRYPTKEY(key));
    if (prov)
        CryptReleaseContext(HCRYPTPROV(prov), 0);
    return 0;
}

u64 ContainerName(VmThread& t, const u64* a) {
    DWORD size = 0;
    HCRYPTPROV prov = HCRYPTPROV(ArgLong(a, 0));
    if (!CryptGetProvParam(prov, PP_CONTAINER, nullptr, &size, 0))
        return Fail(t, "java/security/ProviderException");
    std::string name(size, '\0');
    if (!CryptGetProvParam(prov, PP_CONTAINER, reinterpret_cast<BYTE*>(name.data()), &size, 0))
        return Fail(t, "java/security/ProviderException");
    name.resize(std::strlen(name.c_str()));
    return Ret(Str(t, name));
}

u64 KeyType(VmThread& t, const u64* a) {
    ALG_ID alg = 0;
    DWORD size = sizeof(alg);
    if (!CryptGetKeyParam(HCRYPTKEY(ArgLong(a, 0)), KP_ALGID, reinterpret_cast<BYTE*>(&alg), &size, 0))
        return Fail(t, "java/security/ProviderException");
    return Ret(Str(t, alg == CALG_RSA_SIGN ? "Signature" : alg == CALG_RSA_KEYX ? "Exchange" : std::to_string(alg)));
}

// CKeyPairGenerator.RSA.generateCKeyPair: a new exportable key pair in the named container.
u64 GenerateKeyPair(VmThread& t, const u64* a) {
    std::string alg = Utf8(t, ArgRef(a, 0));
    i32 size = ArgInt(a, 1);
    std::wstring container = Wide(t, ArgRef(a, 2));
    HCRYPTPROV prov = OpenContainer(container);
    if (!prov)
        return Fail(t, "java/security/KeyException");
    HCRYPTKEY key;
    if (!CryptGenKey(prov, AT_KEYEXCHANGE, DWORD(size) << 16 | CRYPT_EXPORTABLE, &key)) {
        DWORD error = GetLastError();
        CryptReleaseContext(prov, 0);
        return Fail(t, "java/security/KeyException", error);
    }
    Vm& vm = V(t);
    constexpr std::string_view Pair = "sun/security/mscapi/CKeyPair";
    if (!vm.Initialize(t, vm.Class(Pair)))
        return 0;
    RootScope roots(t);
    Object* name = roots(Str(t, alg));
    Object* pair = roots(vm.New(t, vm.Class(Pair)));
    if (!pair)
        return 0;
    u64 args[] = {Ret(pair), Ret(name), u64(prov), u64(key), u64(size)};
    vm.Call(t, vm.Method(Pair, "<init>", "(Ljava/lang/String;JJI)V"), args, 5);
    return t.exception ? 0 : Ret(pair);
}

// CPublicKey.getPublicKeyBlob: a CryptoAPI PUBLICKEYBLOB for RSA keys, a BCRYPT_ECCPUBLIC_BLOB for EC ones.
u64 PublicKeyBlob(VmThread& t, const u64* a) {
    i64 prov = ArgLong(a, 1), key = ArgLong(a, 2);
    if (key) {
        DWORD size = 0;
        if (!CryptExportKey(HCRYPTKEY(key), 0, PUBLICKEYBLOB, 0, nullptr, &size))
            return Fail(t, "java/security/KeyException");
        std::vector<u8> blob(size);
        if (!CryptExportKey(HCRYPTKEY(key), 0, PUBLICKEYBLOB, 0, blob.data(), &size))
            return Fail(t, "java/security/KeyException");
        return Ret(Bytes(t, blob.data(), size));
    }
    auto handle = NCRYPT_KEY_HANDLE(prov);
    wchar_t group[64] = {};
    DWORD got = 0;
    NCryptGetProperty(handle, NCRYPT_ALGORITHM_GROUP_PROPERTY, reinterpret_cast<PBYTE>(group), sizeof(group), &got, 0);
    bool rsa = std::wcscmp(group, NCRYPT_RSA_ALGORITHM_GROUP) == 0;
    const wchar_t* type = rsa ? BCRYPT_RSAPUBLIC_BLOB : BCRYPT_ECCPUBLIC_BLOB;
    DWORD size = 0;
    SECURITY_STATUS s = NCryptExportKey(handle, 0, type, nullptr, nullptr, 0, &size, NCRYPT_SILENT_FLAG);
    std::vector<u8> blob(size);
    if (s == ERROR_SUCCESS)
        s = NCryptExportKey(handle, 0, type, nullptr, blob.data(), size, &size, NCRYPT_SILENT_FLAG);
    if (s != ERROR_SUCCESS)
        return Fail(t, "java/security/KeyException", DWORD(s));
    if (!rsa)
        return Ret(Bytes(t, blob.data(), size));
    // A CNG RSA key, recast as the CryptoAPI blob the Java side parses: big-endian exponent and modulus become the
    // little-endian modulus after a header.
    auto* b = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    const u8* exponent = blob.data() + sizeof(*b);
    const u8* modulus = exponent + b->cbPublicExp;
    std::vector<u8> out(sizeof(BLOBHEADER) + sizeof(RSAPUBKEY) + b->cbModulus);
    *reinterpret_cast<BLOBHEADER*>(out.data()) = {PUBLICKEYBLOB, CUR_BLOB_VERSION, 0, CALG_RSA_KEYX};
    u32 e = 0;
    for (ULONG i = 0; i < b->cbPublicExp; ++i)
        e = e << 8 | exponent[i];
    *reinterpret_cast<RSAPUBKEY*>(out.data() + sizeof(BLOBHEADER)) = {0x31415352 /* RSA1 */, b->BitLength, e};
    u8* m = out.data() + sizeof(BLOBHEADER) + sizeof(RSAPUBKEY);
    for (ULONG i = 0; i < b->cbModulus; ++i)
        m[i] = modulus[b->cbModulus - 1 - i];
    return Ret(Bytes(t, out.data(), out.size()));
}

// CRSAPublicKey.getExponent / getModulus: big-endian numbers out of a PUBLICKEYBLOB.
u64 BlobExponent(VmThread& t, const u64* a) {
    std::vector<u8> blob = ByteVector(ArgRef(a, 1));
    if (blob.size() < sizeof(BLOBHEADER) + sizeof(RSAPUBKEY))
        return Throw(t, "java/security/KeyException", "invalid public key blob");
    u32 e = reinterpret_cast<RSAPUBKEY*>(blob.data() + sizeof(BLOBHEADER))->pubexp;
    u8 big[4] = {u8(e >> 24), u8(e >> 16), u8(e >> 8), u8(e)};
    return Ret(Bytes(t, big, 4));
}

u64 BlobModulus(VmThread& t, const u64* a) {
    std::vector<u8> blob = ByteVector(ArgRef(a, 1));
    usize at = sizeof(BLOBHEADER) + sizeof(RSAPUBKEY);
    if (blob.size() < at)
        return Throw(t, "java/security/KeyException", "invalid public key blob");
    usize n = std::min<usize>(reinterpret_cast<RSAPUBKEY*>(blob.data() + sizeof(BLOBHEADER))->bitlen / 8, blob.size() - at);
    std::vector<u8> big(n);
    for (usize i = 0; i < n; ++i)
        big[i] = blob[at + n - 1 - i];
    return Ret(Bytes(t, big.data(), n));
}

// CSignature.RSA.generatePublicKeyBlob: an RSA public key as a PUBLICKEYBLOB.
u64 GeneratePublicKeyBlob(VmThread& t, const u64* a) {
    i32 bits = ArgInt(a, 0);
    std::vector<u8> blob(sizeof(BLOBHEADER) + sizeof(RSAPUBKEY));
    *reinterpret_cast<BLOBHEADER*>(blob.data()) = {PUBLICKEYBLOB, CUR_BLOB_VERSION, 0, CALG_RSA_KEYX};
    *reinterpret_cast<RSAPUBKEY*>(blob.data() + sizeof(BLOBHEADER)) = {0x31415352, DWORD(bits), Exponent(ArgRef(a, 2))};
    PutLittle(blob, ArgRef(a, 1), usize(bits) / 8);
    return Ret(Bytes(t, blob.data(), blob.size()));
}

u64 ImportPublicKey(VmThread& t, const u64* a) {
    std::string alg = Utf8(t, ArgRef(a, 0));
    std::vector<u8> blob = ByteVector(ArgRef(a, 1));
    HCRYPTPROV prov;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        return Fail(t, "java/security/KeyStoreException");
    HCRYPTKEY key;
    if (!CryptImportKey(prov, blob.data(), DWORD(blob.size()), 0, CRYPT_EXPORTABLE, &key)) {
        DWORD error = GetLastError();
        CryptReleaseContext(prov, 0);
        return Fail(t, "java/security/KeyStoreException", error);
    }
    return Ret(MakeKey(t, "sun/security/mscapi/CPublicKey", alg, i64(prov), i64(key), ArgInt(a, 2)));
}

u64 ImportEcPublicKey(VmThread& t, const u64* a) {
    std::string alg = Utf8(t, ArgRef(a, 0));
    std::vector<u8> blob = ByteVector(ArgRef(a, 1));
    NCRYPT_PROV_HANDLE provider;
    SECURITY_STATUS s = NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0);
    if (s != ERROR_SUCCESS)
        return Fail(t, "java/security/KeyStoreException", DWORD(s));
    NCRYPT_KEY_HANDLE key;
    s = NCryptImportKey(provider, 0, BCRYPT_ECCPUBLIC_BLOB, nullptr, &key, blob.data(), DWORD(blob.size()), 0);
    NCryptFreeObject(provider);
    if (s != ERROR_SUCCESS)
        return Fail(t, "java/security/KeyStoreException", DWORD(s));
    return Ret(MakeKey(t, "sun/security/mscapi/CPublicKey", alg, i64(key), 0, ArgInt(a, 2)));
}

ALG_ID HashAlgorithm(std::string_view name) {
    if (name == "SHA" || name == "SHA1" || name == "SHA-1")
        return CALG_SHA1;
    if (name == "SHA-256" || name == "SHA256")
        return CALG_SHA_256;
    if (name == "SHA-384" || name == "SHA384")
        return CALG_SHA_384;
    if (name == "SHA-512" || name == "SHA512")
        return CALG_SHA_512;
    if (name == "MD5")
        return CALG_MD5;
    if (name == "MD2")
        return CALG_MD2;
    if (name == "SHA1+MD5")
        return CALG_SSL3_SHAMD5;
    return 0;
}

// The CNG name of a hash, or null for none.
const wchar_t* CngHash(std::string_view name) {
    switch (HashAlgorithm(name)) {
    case CALG_SHA1:
        return BCRYPT_SHA1_ALGORITHM;
    case CALG_SHA_256:
        return BCRYPT_SHA256_ALGORITHM;
    case CALG_SHA_384:
        return BCRYPT_SHA384_ALGORITHM;
    case CALG_SHA_512:
        return BCRYPT_SHA512_ALGORITHM;
    case CALG_MD5:
        return BCRYPT_MD5_ALGORITHM;
    case CALG_MD2:
        return BCRYPT_MD2_ALGORITHM;
    default:
        return nullptr;
    }
}

// A hash object holding the given value, on the key's provider or, when that provider knows no SHA-2, on an
// AES provider opened on the same container.
bool HashWithValue(HCRYPTPROV& prov, bool& ownProv, ALG_ID alg, const std::vector<u8>& value, HCRYPTHASH& hash) {
    ownProv = false;
    if (!CryptCreateHash(prov, alg, 0, 0, &hash)) {
        if (GetLastError() != NTE_BAD_ALGID)
            return false;
        std::wstring container, provider;
        DWORD type;
        if (!ProviderInfo(prov, container, provider, type))
            return false;
        HCRYPTPROV aes;
        if (!CryptAcquireContextW(&aes, container.c_str(), nullptr, PROV_RSA_AES, 0))
            return false;
        prov = aes, ownProv = true;
        if (!CryptCreateHash(prov, alg, 0, 0, &hash))
            return false;
    }
    return CryptSetHashParam(hash, HP_HASHVAL, value.data(), 0);
}

// CSignature.signHash: a CryptoAPI signature of the hash, little-endian.
u64 SignHash(VmThread& t, const u64* a) {
    bool noHashOid = a[0] & 1;
    std::vector<u8> value = ByteVector(ArgRef(a, 1), ArgInt(a, 2));
    ALG_ID alg = HashAlgorithm(Utf8(t, ArgRef(a, 3)));
    HCRYPTPROV prov = HCRYPTPROV(ArgLong(a, 4));
    HCRYPTKEY key = HCRYPTKEY(ArgLong(a, 5));
    bool ownProv;
    HCRYPTHASH hash = 0;
    if (!HashWithValue(prov, ownProv, alg, value, hash))
        return Fail(t, "java/security/SignatureException");
    ALG_ID keyAlg = 0;
    DWORD size = sizeof(keyAlg);
    DWORD spec = CryptGetKeyParam(key, KP_ALGID, reinterpret_cast<BYTE*>(&keyAlg), &size, 0) && keyAlg == CALG_RSA_SIGN
                     ? AT_SIGNATURE
                     : AT_KEYEXCHANGE;
    DWORD flags = noHashOid ? CRYPT_NOHASHOID : 0, length = 0;
    std::vector<u8> signature;
    bool ok = CryptSignHashW(hash, spec, nullptr, flags, nullptr, &length);
    if (ok) {
        signature.resize(length);
        ok = CryptSignHashW(hash, spec, nullptr, flags, signature.data(), &length);
    }
    DWORD error = GetLastError();
    CryptDestroyHash(hash);
    if (ownProv)
        CryptReleaseContext(prov, 0);
    if (!ok)
        return Fail(t, "java/security/SignatureException", error);
    return Ret(Bytes(t, signature.data(), length));
}

u64 VerifySignedHash(VmThread& t, const u64* a) {
    std::vector<u8> value = ByteVector(ArgRef(a, 0), ArgInt(a, 1));
    ALG_ID alg = HashAlgorithm(Utf8(t, ArgRef(a, 2)));
    std::vector<u8> signature = ByteVector(ArgRef(a, 3), ArgInt(a, 4));
    HCRYPTPROV prov = HCRYPTPROV(ArgLong(a, 5));
    HCRYPTKEY key = HCRYPTKEY(ArgLong(a, 6));
    bool ownProv;
    HCRYPTHASH hash = 0;
    if (!HashWithValue(prov, ownProv, alg, value, hash))
        return Fail(t, "java/security/SignatureException");
    bool ok = CryptVerifySignatureW(hash, signature.data(), DWORD(signature.size()), key, nullptr, 0);
    DWORD error = GetLastError();
    CryptDestroyHash(hash);
    if (ownProv)
        CryptReleaseContext(prov, 0);
    if (!ok && error != DWORD(NTE_BAD_SIGNATURE))
        return Fail(t, "java/security/SignatureException", error);
    return ok;
}

// The CNG handle of a key: its own for a CNG key, translated for a CryptoAPI one.
NCRYPT_KEY_HANDLE CngKey(i64 prov, i64 key, bool& owned, SECURITY_STATUS& s) {
    owned = false;
    s = ERROR_SUCCESS;
    if (!key)
        return NCRYPT_KEY_HANDLE(prov);
    NCRYPT_KEY_HANDLE handle = 0;
    s = NCryptTranslateHandle(nullptr, &handle, HCRYPTPROV(prov), HCRYPTKEY(key), 0, 0);
    owned = s == ERROR_SUCCESS;
    return handle;
}

// Padding of a CNG signature: none for ECDSA (type 0), PKCS #1 v1.5 (1) or PSS (2).
struct CngPadding {
    BCRYPT_PKCS1_PADDING_INFO pkcs1{};
    BCRYPT_PSS_PADDING_INFO pss{};
    void* info = nullptr;
    DWORD flags = 0;
    CngPadding(i32 type, const wchar_t* hash, i32 salt) {
        if (type == 1) {
            pkcs1.pszAlgId = hash;
            info = &pkcs1, flags = BCRYPT_PAD_PKCS1;
        } else if (type == 2) {
            pss = {hash, ULONG(salt)};
            info = &pss, flags = BCRYPT_PAD_PSS;
        }
    }
};

u64 SignCngHash(VmThread& t, const u64* a) {
    i32 type = ArgInt(a, 0);
    std::vector<u8> value = ByteVector(ArgRef(a, 1), ArgInt(a, 2));
    CngPadding padding(type, CngHash(Utf8(t, ArgRef(a, 4))), ArgInt(a, 3));
    bool owned;
    SECURITY_STATUS s;
    NCRYPT_KEY_HANDLE key = CngKey(ArgLong(a, 5), ArgLong(a, 6), owned, s);
    DWORD length = 0;
    std::vector<u8> signature;
    if (s == ERROR_SUCCESS)
        s = NCryptSignHash(key, padding.info, value.data(), DWORD(value.size()), nullptr, 0, &length, padding.flags);
    if (s == ERROR_SUCCESS) {
        signature.resize(length);
        s = NCryptSignHash(key, padding.info, value.data(), DWORD(value.size()), signature.data(), length, &length,
                           padding.flags);
    }
    if (owned)
        NCryptFreeObject(key);
    if (s != ERROR_SUCCESS)
        return Fail(t, "java/security/SignatureException", DWORD(s));
    return Ret(Bytes(t, signature.data(), length));
}

u64 VerifyCngSignedHash(VmThread& t, const u64* a) {
    i32 type = ArgInt(a, 0);
    std::vector<u8> value = ByteVector(ArgRef(a, 1), ArgInt(a, 2));
    std::vector<u8> signature = ByteVector(ArgRef(a, 3), ArgInt(a, 4));
    CngPadding padding(type, CngHash(Utf8(t, ArgRef(a, 6))), ArgInt(a, 5));
    bool owned;
    SECURITY_STATUS s;
    NCRYPT_KEY_HANDLE key = CngKey(ArgLong(a, 7), ArgLong(a, 8), owned, s);
    if (s == ERROR_SUCCESS)
        s = NCryptVerifySignature(key, padding.info, value.data(), DWORD(value.size()), signature.data(),
                                  DWORD(signature.size()), padding.flags);
    if (owned)
        NCryptFreeObject(key);
    if (s == NTE_BAD_SIGNATURE)
        return 0;
    if (s != ERROR_SUCCESS)
        return Fail(t, "java/security/SignatureException", DWORD(s));
    return 1;
}

// CRSACipher: PKCS #1 v1.5 RSA with a key of the store. CryptoAPI works little-endian, Java big-endian. A failure
// is reported through status[0] rather than thrown, so a padding error takes the same path as success.
u64 EncryptDecrypt(VmThread& t, const u64* a) {
    auto* status = static_cast<Array*>(ArgRef(a, 0));
    std::vector<u8> data = ByteVector(ArgRef(a, 1), ArgInt(a, 2));
    HCRYPTKEY key = HCRYPTKEY(ArgLong(a, 3));
    bool encrypt = a[4] & 1;
    DWORD size = DWORD(data.size());
    bool ok;
    if (encrypt) {
        DWORD needed = size;
        ok = CryptEncrypt(key, 0, TRUE, 0, nullptr, &needed, 0);
        data.resize(std::max(needed, size));
        ok = ok && CryptEncrypt(key, 0, TRUE, 0, data.data(), &size, DWORD(data.size()));
        std::reverse(data.begin(), data.begin() + size);
    } else {
        std::reverse(data.begin(), data.end());
        ok = CryptDecrypt(key, 0, TRUE, 0, data.data(), &size);
    }
    if (!ok) {
        if (status && status->length > 0)
            status->Elements<i32>()[0] = i32(GetLastError());
        return 0;
    }
    return Ret(Bytes(t, data.data(), size));
}

u64 CngEncryptDecrypt(VmThread& t, const u64* a) {
    auto* status = static_cast<Array*>(ArgRef(a, 0));
    std::vector<u8> data = ByteVector(ArgRef(a, 1), ArgInt(a, 2));
    auto key = NCRYPT_KEY_HANDLE(ArgLong(a, 3));
    bool encrypt = a[4] & 1;
    DWORD size = 0;
    auto run = [&](u8* out, DWORD capacity) {
        return encrypt ? NCryptEncrypt(key, data.data(), DWORD(data.size()), nullptr, out, capacity, &size,
                                       NCRYPT_PAD_PKCS1_FLAG)
                       : NCryptDecrypt(key, data.data(), DWORD(data.size()), nullptr, out, capacity, &size,
                                       NCRYPT_PAD_PKCS1_FLAG);
    };
    SECURITY_STATUS s = run(nullptr, 0);
    std::vector<u8> out(size);
    if (s == ERROR_SUCCESS)
        s = run(out.data(), DWORD(out.size()));
    if (s != ERROR_SUCCESS) {
        if (status && status->length > 0)
            status->Elements<i32>()[0] = i32(s);
        return 0;
    }
    return Ret(Bytes(t, out.data(), size));
}

// PRNG: seeds from the system's generator.
u64 PrngContext(VmThread&, const u64*) {
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT | CRYPT_SILENT))
        return 0;
    return RetLong(i64(prov));
}

u64 PrngRelease(VmThread&, const u64* a) {
    if (i64 prov = ArgLong(a, 0))
        CryptReleaseContext(HCRYPTPROV(prov), 0);
    return 0;
}

// generateSeed(ctx, length, seed): with a negative length mixes seed in and returns nothing; with a positive one
// returns that many new bytes; with zero fills seed itself and returns it.
u64 PrngSeed(VmThread& t, const u64* a) {
    HCRYPTPROV prov = HCRYPTPROV(ArgLong(a, 0));
    i32 length = ArgInt(a, 1);
    auto* seed = static_cast<Array*>(ArgRef(a, 2));
    bool own = !prov;
    if (own && !CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT | CRYPT_SILENT))
        return Fail(t, "java/security/ProviderException");
    u64 r = 0;
    if (length < 0) {
        std::vector<u8> mix = ByteVector(seed);
        if (!mix.empty() && !CryptGenRandom(prov, DWORD(mix.size()), mix.data()))
            r = Fail(t, "java/security/ProviderException");
    } else if (length > 0) {
        std::vector<u8> bytes(static_cast<usize>(length));
        if (!CryptGenRandom(prov, DWORD(length), bytes.data()))
            r = Fail(t, "java/security/ProviderException");
        else
            r = Ret(Bytes(t, bytes.data(), bytes.size()));
    } else if (seed) {
        if (!CryptGenRandom(prov, DWORD(seed->length), seed->Elements<u8>()))
            r = Fail(t, "java/security/ProviderException");
        else
            r = Ret(seed);
    }
    if (own)
        CryptReleaseContext(prov, 0);
    return r;
}

} // namespace

void RegisterMscapiNatives(Natives& n) {
    n.Register(KeyStore, "loadKeysOrCertificateChains", "(Ljava/lang/String;I)V", LoadKeysOrChains);
    n.Register(KeyStore, "storeCertificate", "(Ljava/lang/String;Ljava/lang/String;[BIJJ)V", StoreCertificate);
    n.Register(KeyStore, "removeCertificate", "(Ljava/lang/String;Ljava/lang/String;[BI)V", RemoveCertificate);
    n.Register(KeyStore, "destroyKeyContainer", "(Ljava/lang/String;)V", DestroyKeyContainer);
    n.Register(KeyStore, "removeCngKey", "(J)V", RemoveCngKey);
    n.Register(KeyStore, "generateRSAPrivateKeyBlob", "(I[B[B[B[B[B[B[B[B)[B", PrivateKeyBlob);
    n.Register(KeyStore, "storePrivateKey", "", StorePrivateKey);
    constexpr std::string_view Key = "sun/security/mscapi/CKey";
    n.Register(Key, "cleanUp", "(JJ)V", CleanUp);
    n.Register(Key, "getContainerName", "(J)Ljava/lang/String;", ContainerName);
    n.Register(Key, "getKeyType", "(J)Ljava/lang/String;", KeyType);
    n.Register("sun/security/mscapi/CKeyPairGenerator$RSA", "generateCKeyPair", "", GenerateKeyPair);
    n.Register("sun/security/mscapi/CPublicKey", "getPublicKeyBlob", "(JJ)[B", PublicKeyBlob);
    n.Register("sun/security/mscapi/CPublicKey$CRSAPublicKey", "getExponent", "([B)[B", BlobExponent);
    n.Register("sun/security/mscapi/CPublicKey$CRSAPublicKey", "getModulus", "([B)[B", BlobModulus);
    constexpr std::string_view Sig = "sun/security/mscapi/CSignature";
    n.Register("sun/security/mscapi/CSignature$RSA", "generatePublicKeyBlob", "(I[B[B)[B", GeneratePublicKeyBlob);
    n.Register(Sig, "importPublicKey", "", ImportPublicKey);
    n.Register(Sig, "importECPublicKey", "", ImportEcPublicKey);
    n.Register(Sig, "signHash", "", SignHash);
    n.Register(Sig, "verifySignedHash", "", VerifySignedHash);
    n.Register(Sig, "signCngHash", "", SignCngHash);
    n.Register(Sig, "verifyCngSignedHash", "", VerifyCngSignedHash);
    n.Register("sun/security/mscapi/CRSACipher", "encryptDecrypt", "([I[BIJZ)[B", EncryptDecrypt);
    n.Register("sun/security/mscapi/CRSACipher", "cngEncryptDecrypt", "([I[BIJZ)[B", CngEncryptDecrypt);
    n.Register("sun/security/mscapi/PRNG", "getContext", "()J", PrngContext);
    n.Register("sun/security/mscapi/PRNG", "releaseContext", "(J)V", PrngRelease);
    n.Register("sun/security/mscapi/PRNG", "generateSeed", "(JI[B)[B", PrngSeed);
}

} // namespace Rift::Runtime
