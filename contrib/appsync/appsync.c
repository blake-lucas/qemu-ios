// Light Touch AppSync: process-local installation hooks for iOS 2.x-6.x.
// Injected only into installd or mobile_installation_proxy. Symbol-bound dyld
// interposition preserves original signing information and valid certificates;
// the legacy fallback supplies the two fields required by verify_signer_identity.
// See README.md for prior art and the emulator kernel execution policy.

#include "appsync_cert.h"

typedef unsigned char Boolean;

// ---- minimal CoreFoundation / Security decls (no SDK headers needed) -------
typedef const struct __CFString      *CFStringRef;
typedef const struct __CFDictionary  *CFDictionaryRef;
typedef struct __CFDictionary        *CFMutableDictionaryRef;
typedef const struct __CFAllocator   *CFAllocatorRef;
typedef const struct __CFData        *CFDataRef;
typedef const void                   *CFTypeRef;
typedef signed long                   CFIndex;

extern const CFAllocatorRef kCFAllocatorDefault;
// These exports are callback STRUCTS, not pointers. Passing the version word
// as a pointer disabled value retention and left SignerCertificate dangling.
typedef struct {
    CFIndex version;
    const void *retain, *release, *copyDescription, *equal, *hash;
} CFDictionaryKeyCallBacks;
typedef struct {
    CFIndex version;
    const void *retain, *release, *copyDescription, *equal;
} CFDictionaryValueCallBacks;
extern const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks;
extern const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks;
extern const void *const kCFBooleanTrue;   // CFBooleanRef singleton (a pointer value)
extern CFDataRef   CFDataCreate(CFAllocatorRef, const unsigned char *, CFIndex);
extern CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex,
                                    const void *, const void *);
extern void        CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *);
extern void        CFRelease(CFTypeRef);

// libmis exports these keys; installd imports them, so they resolve at load.
extern const CFStringRef kMISValidationInfoValidatedByProfile;
extern const CFStringRef kMISValidationInfoSignerCertificate;

// SecCertificateRef from DER; installd stores it under the signer key.
typedef struct __SecCertificate *SecCertificateRef;
extern SecCertificateRef SecCertificateCreateWithData(CFAllocatorRef, CFDataRef);
extern CFStringRef SecCertificateCopySubjectSummary(SecCertificateRef);
extern CFTypeRef CFRetain(CFTypeRef);
extern unsigned long CFGetTypeID(CFTypeRef);
extern unsigned long CFDataGetTypeID(void);
extern CFIndex CFDataGetLength(CFDataRef);
extern const unsigned char *CFDataGetBytePtr(CFDataRef);
extern int memcmp(const void *, const void *, unsigned long);
extern void *memchr(const void *, int, unsigned long);
extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, unsigned int);
extern void *dlsym(void *, const char *);
#ifndef RTLD_NEXT
#define RTLD_NEXT ((void *)-1L)
#endif
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void *)-2L)
#endif
extern void *dlopen(const char *, int);

// The original of a hooked function. Every iOS before 10 inserts this library and interposes: the next definition
// is the original. On iOS 10 (loaded by installd's and amfid's own load command) dyld answered these lookups with the
// hook itself (installd recursed until its stack ran out), so the original comes from this library's interposition
// table: dyld binds each entry's original to the real function and never interposes the table itself.
static const void *as_interposed_original(const void *hook);
static void *as_original(const char *library, const char *name, const void *hook) {
    void *p = dlsym(RTLD_NEXT, name);
    if (p && p != hook) return p;
    const void *o = as_interposed_original(hook);
    if (o && o != hook) return (void *)o;
    void *h = dlopen(library, 0x10 | 0x1); // RTLD_NOLOAD | RTLD_LAZY: only if the program has it already
    p = h ? dlsym(h, name) : 0;
    return p != hook ? p : 0;
}
#define AS_LIBMIS "/usr/lib/libmis.dylib"
#define AS_SECURITY "/System/Library/Frameworks/Security.framework/Security"

// iOS 6 installd also requires the code-signing identifier and entitlements.
// Those keys are absent before iOS 6, so they are resolved at runtime.
extern CFIndex CFStringGetLength(CFStringRef);
extern Boolean CFStringGetCString(CFStringRef, char *, CFIndex, unsigned int);
extern CFTypeRef CFPropertyListCreateFromXMLData(CFAllocatorRef, CFDataRef, unsigned long, CFStringRef *);
extern unsigned long CFDictionaryGetTypeID(void);
extern int open(const char *, int, ...);
extern long pread(int, void *, unsigned long, long long);
extern int close(int);
extern void *malloc(unsigned long);
extern void free(void *);

extern const char *getprogname(void);
extern int strcmp(const char *, const char *);
static int in_installd(void) {
    const char *p = getprogname();
    return p && (!strcmp(p, "installd") || !strcmp(p, "mobile_installation_proxy"));
}

// Resolve the original rather than replacing Apple's signing information. This
// follows AppSync Unified's original-first behavior; the legacy fallback below
// remains necessary for 2.x-5.x installation services on fresh emulator stores.
int MISValidateSignature(void *, void *);
int MISValidateSignatureAndCopyInfo(void *, void *, CFDictionaryRef *);

static int as_MISValidateSignature(void *path, void *options) {
    // The old two-argument API returns no metadata. Keep the proven 2.x path:
    // its original verifier contributes nothing to the installation result.
    if (in_installd()) return 0;
    int (*real)(void *, void *) = dlsym(RTLD_NEXT, "MISValidateSignature");
    return real ? real(path, options) : -1;
}

static unsigned be32(const unsigned char *p) {
    return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

// Load commands are the app's to lay out: a cmdsize that isn't a multiple of 4 leaves the next one unaligned.
static unsigned le32(const unsigned char *p) {
    return (unsigned)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0];
}

/* Fat apps may put ARM64 first (Pages 2.0 does). This emulator's installd
 * needs the supported 32-bit ARM slice's signing metadata. */
static long appsync_arm32_slice(const unsigned char *header, unsigned size) {
    if (size < 8) return -1;
    if (be32(header) != 0xcafebabe) return 0;
    unsigned count = be32(header + 4);
    if (!count || count > (size - 8) / 20) return -1;
    for (unsigned i = 0; i < count; i++) {
        const unsigned char *arch = header + 8 + 20 * i;
        if (be32(arch) == 12) {
            unsigned offset = be32(arch + 8);
            return offset && offset <= 0x7fffffff ? (long)offset : -1;
        }
    }
    return -1;
}

// Read the first Mach-O slice's identifier and entitlements from its embedded
// signature. A missing or malformed signature leaves both outputs untouched.
// The load commands are read whole: Chrome 21's take 4556 bytes, and with the
// first 4 KiB only its LC_CODE_SIGNATURE (the last) was never found, so 6.x
// installd refused it (code_info_identifier=n, InstallMapUpdateFailed).
#define HEADER_BYTES 65536
extern CFTypeRef CFDictionaryGetValue(CFDictionaryRef, const void *);
extern unsigned long CFStringGetTypeID(void);
extern int snprintf(char *, unsigned long, const char *, ...);
static void executable_signature_info(CFStringRef, CFStringRef *, CFTypeRef *);

extern Boolean CFEqual(CFTypeRef, CFTypeRef);
extern CFMutableDictionaryRef CFDictionaryCreateMutableCopy(CFAllocatorRef, CFIndex, CFDictionaryRef);

/* From iOS 10 installd refuses an app whose signing identifier isn't its bundle identifier, or that has no
 * application-identifier entitlement. An App Store copy has both; a copy re-signed by hand (ldid names the signature
 * after the file) or signed without entitlements often hasn't, and neither matters once installed: the identity
 * installd records is the bundle's. So the synthesized info names the bundle identifier, and adds that entitlement
 * as the bundle identifier where the signature has none. */
static void bundle_identity(CFTypeRef plist, CFStringRef *ident, CFTypeRef *ents) {
    CFStringRef key = CFStringCreateWithCString(0, "CFBundleIdentifier", 0x08000100);
    CFTypeRef bundle = CFDictionaryGetValue((CFDictionaryRef)plist, key);
    CFRelease((CFTypeRef)key);
    if (!bundle || CFGetTypeID(bundle) != CFStringGetTypeID()) return;
    if (!*ident || !CFEqual((CFTypeRef)*ident, bundle)) {
        if (*ident) CFRelease((CFTypeRef)*ident);
        *ident = (CFStringRef)CFRetain(bundle);
    }
    CFStringRef app = CFStringCreateWithCString(0, "application-identifier", 0x08000100);
    if (!*ents || !CFDictionaryGetValue((CFDictionaryRef)*ents, app)) {
        CFMutableDictionaryRef d = *ents
            ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)*ents)
            : CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
        if (d) {
            CFDictionarySetValue(d, app, bundle);
            if (*ents) CFRelease(*ents);
            *ents = d;
        }
    }
    CFRelease((CFTypeRef)app);
}

/* Modern installation services pass a bundle directory. Resolve only its
 * declared executable; the embedded signature remains the metadata source. */
static int bundle_signature_info(const char *bundle, CFStringRef *ident, CFTypeRef *ents) {
    char file[1400], executable[256];
    int length = snprintf(file, sizeof file, "%s/Info.plist", bundle);
    if (length < 0 || (unsigned)length >= sizeof file) return 0;
    int fd = open(file, 0);
    if (fd < 0) return 0;
    unsigned char *bytes = malloc(HEADER_BYTES);
    long n = bytes ? pread(fd, bytes, HEADER_BYTES, 0) : -1;
    close(fd);
    if (n <= 0 || n == HEADER_BYTES) { free(bytes); return 0; }
    CFDataRef data = CFDataCreate(0, bytes, n);
    free(bytes);
    CFTypeRef plist = data ? CFPropertyListCreateFromXMLData(0, data, 0, 0) : 0;
    if (data) CFRelease((CFTypeRef)data);
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist) CFRelease(plist);
        return 0;
    }
    CFStringRef key = CFStringCreateWithCString(0, "CFBundleExecutable", 0x08000100);
    CFTypeRef value = CFDictionaryGetValue((CFDictionaryRef)plist, key);
    CFRelease((CFTypeRef)key);
    if (!value || CFGetTypeID(value) != CFStringGetTypeID() ||
        !CFStringGetCString((CFStringRef)value, executable, sizeof executable, 0x08000100) ||
        !executable[0] || !strcmp(executable, ".") || !strcmp(executable, "..")) {
        CFRelease(plist);
        return 0;
    }
    for (unsigned i = 0; executable[i]; i++) {
        if (executable[i] == '/') { CFRelease(plist); return 0; }
    }
    length = snprintf(file, sizeof file, "%s/%s", bundle, executable);
    if (length > 0 && (unsigned)length < sizeof file) {
        CFStringRef path = CFStringCreateWithCString(0, file, 0x08000100);
        executable_signature_info(path, ident, ents);
        CFRelease((CFTypeRef)path);
    }
    bundle_identity(plist, ident, ents);
    CFRelease(plist);
    return 1;
}

static void executable_signature_info(CFStringRef path, CFStringRef *ident, CFTypeRef *ents) {
    char file[1024];
    if (!path || !CFStringGetCString(path, file, sizeof file, 0x08000100)) return;
    int fd = open(file, 0);
    if (fd < 0) return;
    unsigned char *h = malloc(HEADER_BYTES);
    if (!h) { close(fd); return; }
    long n = pread(fd, h, HEADER_BYTES, 0);
    long base = n > 0 ? appsync_arm32_slice(h, n) : -1;
    if (base < 0) { free(h); close(fd); return; }
    if (base) {
        n = pread(fd, h, HEADER_BYTES, base);
    }
    unsigned sigoff = 0, siglen = 0;
    if (n >= 28 && be32(h) == 0xcefaedfe) {   // little-endian 32-bit Mach-O
        unsigned ncmds = le32(h + 16), off = 28;
        for (unsigned i = 0; i < ncmds && off + 16 <= (unsigned)n; i++) {
            const unsigned char *lc = h + off;
            unsigned size = le32(lc + 4);
            if (le32(lc) == 0x1d) { sigoff = le32(lc + 8); siglen = le32(lc + 12); break; }
            if (size < 8 || size > (unsigned)n - off) break;   /* no wrap past the header read */
            off += size;
        }
    }
    unsigned char *b = siglen >= 12 && siglen < (1u << 24) ? malloc(siglen) : 0;
    if (b && pread(fd, b, siglen, base + sigoff) == (long)siglen && be32(b) == 0xfade0cc0) {
        unsigned count = be32(b + 8);
        for (unsigned i = 0; i < count && 12 + 8 * i + 8 <= siglen; i++) {
            unsigned o = be32(b + 12 + 8 * i + 4);
            if (siglen < 24 || o > siglen - 24) continue;   /* o + 24 could wrap */
            unsigned magic = be32(b + o), len = be32(b + o + 4);
            if (len < 8 || len > siglen - o) continue;   /* the entitlements' len - 8 must not wrap */
            if (magic == 0xfade0c02 && !*ident) {
                unsigned io = be32(b + o + 20);
                if (io < len && memchr(b + o + io, 0, len - io))
                    *ident = CFStringCreateWithCString(kCFAllocatorDefault, (char *)b + o + io, 0x08000100);
            } else if (magic == 0xfade7171 && !*ents) {
                CFDataRef x = CFDataCreate(kCFAllocatorDefault, b + o + 8, len - 8);
                CFTypeRef pl = x ? CFPropertyListCreateFromXMLData(kCFAllocatorDefault, x, 0, 0) : 0;
                if (x) CFRelease((CFTypeRef)x);
                if (pl && CFGetTypeID(pl) != CFDictionaryGetTypeID()) { CFRelease(pl); pl = 0; }
                *ents = pl;
            }
        }
    }
    free(b);
    free(h);
    close(fd);
}

static void signature_info(CFStringRef path, CFStringRef *ident, CFTypeRef *ents) {
    char file[1024];
    if (!path || !CFStringGetCString(path, file, sizeof file, 0x08000100)) return;
    if (!bundle_signature_info(file, ident, ents)) executable_signature_info(path, ident, ents);
}

#include "appsync_ios10.h"

static int as_MISValidateSignatureAndCopyInfo(void *path, void *options,
                                             CFDictionaryRef *info) {
    int (*real)(void *, void *, CFDictionaryRef *) = as_original(AS_LIBMIS, "MISValidateSignatureAndCopyInfo",
        (const void *)as_MISValidateSignatureAndCopyInfo);
    int ios10 = as_ios10();
    if (ios10 && in_installd()) as_rehash_bundle((CFStringRef)path);
    // Copy APIs may leave the out parameter untouched on failure.
    if (info) *info = 0;
    int result = real ? real(path, options, info) : -1;
    if (ios10 && in_amfid()) return as_ios10_amfid(path, options, info, result);
    if (ios10 && in_installd()) AS_LOG("installd: libmis says %#x%s", result, result ? "; supplying signing info" : "");
    if (!in_installd()) return result;
    if (info && !*info) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (!d) return -1;
        CFDataRef der = CFDataCreate(kCFAllocatorDefault,
                                    kAppSyncCertDER, (CFIndex)kAppSyncCertDERLen);
        if (!der) { CFRelease((CFTypeRef)d); return -1; }
        CFDictionarySetValue(d, kMISValidationInfoValidatedByProfile, kCFBooleanTrue);
        CFDictionarySetValue(d, kMISValidationInfoSignerCertificate, der);
        CFRelease((CFTypeRef)der);
        const CFStringRef *ik = dlsym(RTLD_DEFAULT, "kMISValidationInfoSigningID");
        const CFStringRef *ek = dlsym(RTLD_DEFAULT, "kMISValidationInfoEntitlements");
        if (ik || ek) {
            CFStringRef ident = 0;
            CFTypeRef ents = 0;
            signature_info((CFStringRef)path, &ident, &ents);
            if (!ents) ents = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (ik && ident) CFDictionarySetValue(d, *ik, ident);
            if (ek && ents) CFDictionarySetValue(d, *ek, ents);
            if (ident) CFRelease((CFTypeRef)ident);
            if (ents) CFRelease(ents);
        }
        *info = d; // Copy ownership passes to the caller.
    }
    return 0;
}

static int is_appsync_certificate(CFTypeRef value) {
    return value && CFGetTypeID(value) == CFDataGetTypeID() &&
        CFDataGetLength((CFDataRef)value) == (CFIndex)kAppSyncCertDERLen &&
        !memcmp(CFDataGetBytePtr((CFDataRef)value), kAppSyncCertDER, kAppSyncCertDERLen);
}

// Keep real certificates and errors intact. Only our synthetic signing-info
// certificate may use CFData as a stand-in when legacy Security rejects it.
static SecCertificateRef as_SecCertificateCreateWithData(CFAllocatorRef a, CFDataRef d) {
    SecCertificateRef (*real)(CFAllocatorRef, CFDataRef) = as_original(AS_SECURITY, "SecCertificateCreateWithData",
        (const void *)as_SecCertificateCreateWithData);
    SecCertificateRef result = real ? real(a, d) : 0;
    if (!result && in_installd() && is_appsync_certificate((CFTypeRef)d))
        result = (SecCertificateRef)CFRetain((CFTypeRef)d);
    return result;
}

static CFStringRef as_SecCertificateCopySubjectSummary(SecCertificateRef c) {
    if (in_installd() && is_appsync_certificate((CFTypeRef)c))
        return CFStringCreateWithCString(kCFAllocatorDefault, "AppSync", 0x0600);
    CFStringRef (*real)(SecCertificateRef) = as_original(AS_SECURITY, "SecCertificateCopySubjectSummary",
        (const void *)as_SecCertificateCopySubjectSummary);
    return real ? real(c) : 0;
}

// iOS 10's installd also asks for the signer's organization: none for the stand-in (it isn't a certificate).
// Rebound on iOS 10 only, never interposed: older Security may not export it, and an interposition entry's
// original must bind.
static CFTypeRef as_SecCertificateCopyOrganization(SecCertificateRef c) {
    if (in_installd() && is_appsync_certificate((CFTypeRef)c)) return 0;
    CFTypeRef (*real)(SecCertificateRef) = as_original(AS_SECURITY, "SecCertificateCopyOrganization",
        (const void *)as_SecCertificateCopyOrganization);
    return real ? real(c) : 0;
}

// iOS 10's release kernel ignores cs_enforcement_disable=1, leaving CS_ENFORCEMENT (0x1000) set. installd asks
// csops(0, CS_OPS_STATUS, ...) in -[MIGlobalConfiguration codeSigningEnforcementIsDisabled] only to decide whether to
// validate a WatchKit 1.0/2.0 stub executable, which refuses re-signed or decrypted stubs (-256). Clearing the bit in
// installd's answer matches what the boot-arg does on 8.x and 9.x. Rebound on iOS 10 only, like the organization hook:
// older kernels honour the boot-arg already.
static int as_csops(int pid, unsigned int ops, void *useraddr, unsigned long usersize) {
    int (*real)(int, unsigned int, void *, unsigned long) =
        as_original("/usr/lib/libSystem.B.dylib", "csops", (const void *)as_csops);
    int result = real ? real(pid, ops, useraddr, usersize) : -1;
    if (result == 0 && in_installd() && pid == 0 && ops == 0 /* CS_OPS_STATUS */ && useraddr &&
        usersize >= sizeof(unsigned)) {
        unsigned flags;
        memcpy(&flags, useraddr, sizeof flags);
        flags &= ~0x1000u; /* CS_ENFORCEMENT */
        memcpy(useraddr, &flags, sizeof flags);
    }
    return result;
}

// iOS 10: the weak LC_LOAD_DYLIB FirmwareKit gives installd and amfid; their own imports are pointed here.
#ifndef APPSYNC_TEST
__attribute__((constructor)) static void as_ios10_bind(void) {
    if (!as_ios10() || !(in_installd() || in_amfid())) return;
    int mis = as_rebind("_MISValidateSignatureAndCopyInfo", (const void *)as_MISValidateSignatureAndCopyInfo);
    int sec = 0, cs = 0;
    if (in_installd()) {
        sec += as_rebind("_SecCertificateCreateWithData", (const void *)as_SecCertificateCreateWithData);
        sec += as_rebind("_SecCertificateCopySubjectSummary", (const void *)as_SecCertificateCopySubjectSummary);
        sec += as_rebind("_SecCertificateCopyOrganization", (const void *)as_SecCertificateCopyOrganization);
        cs = as_rebind("_csops", (const void *)as_csops);
    }
    AS_LOG("loaded in %s; MIS imports rebound %d, Security %d, csops %d", getprogname(), mis, sec, cs);
}
#endif

// dyld interposition: replace/original pairs in __DATA,__interpose.
#ifndef APPSYNC_TEST
typedef struct { const void *replacement; const void *original; } interpose_t;
__attribute__((used)) static const interpose_t as_interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
    { (const void *)as_MISValidateSignature,        (const void *)MISValidateSignature },
    { (const void *)as_MISValidateSignatureAndCopyInfo, (const void *)MISValidateSignatureAndCopyInfo },
    { (const void *)as_SecCertificateCreateWithData,     (const void *)SecCertificateCreateWithData },
    { (const void *)as_SecCertificateCopySubjectSummary, (const void *)SecCertificateCopySubjectSummary },
};

static const void *as_interposed_original(const void *hook) {
    for (unsigned i = 0; i < sizeof as_interposers / sizeof as_interposers[0]; i++)
        if (as_interposers[i].replacement == hook) return as_interposers[i].original;
    return 0;
}
#else
static const void *as_interposed_original(const void *hook) { (void)hook; return 0; }
#endif
