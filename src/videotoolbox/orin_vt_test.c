/*
 * orin_vt_test.c - Verify OrinVideoToolbox.bundle load + VTRegisterVideoDecoderWithInfo
 * + VTCopyVideoDecoderList visibility on macOS 27.x arm64e.
 */

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <VideoToolbox/VideoToolbox.h>

typedef OSStatus (*OrinVTRegisterFn)(void);
extern OSStatus VTCopyVideoDecoderList(CFDictionaryRef options, CFArrayRef *listOfVideoDecodersOut);

int main(int argc, char **argv) {
    const char *bundle_path = (argc > 1)
        ? argv[1]
        : "./OrinVideoToolbox.bundle/Contents/MacOS/OrinVideoToolbox";

    fprintf(stderr, "orin-vt-test: dlopen(%s)\n", bundle_path);
    void *h = dlopen(bundle_path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "dlopen(%s) failed: %s\n", bundle_path, dlerror());
        return 1;
    }
    OrinVTRegisterFn reg = (OrinVTRegisterFn)dlsym(h, "OrinVTRegisterNVDECDecoders");
    void *h264_fn = dlsym(h, "OrinNVDECH264DecoderCreateInstance");
    void *hevc_fn = dlsym(h, "OrinNVDECHEVCDecoderCreateInstance");
    printf("bundle loaded: reg=%p h264=%p hevc=%p\n", (void *)reg, h264_fn, hevc_fn);
    fflush(stdout);
    if (!reg || !h264_fn || !hevc_fn) {
        dlclose(h);
        return 2;
    }

    fprintf(stderr, "orin-vt-test: calling OrinVTRegisterNVDECDecoders()\n");
    OSStatus rc = reg();
    printf("OrinVTRegisterNVDECDecoders() rc=%d\n", (int)rc);
    fflush(stdout);

    CFArrayRef list = NULL;
    OSStatus lrc = VTCopyVideoDecoderList(NULL, &list);
    printf("VTCopyVideoDecoderList() rc=%d count=%ld\n",
           (int)lrc, list ? (long)CFArrayGetCount(list) : 0L);
    fflush(stdout);
    if (list) {
        CFIndex n = CFArrayGetCount(list);
        for (CFIndex i = 0; i < n; i++) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
            CFTypeRef ct = CFDictionaryGetValue(d, CFSTR("CodecType"));
            if (!ct) ct = CFDictionaryGetValue(d, CFSTR("kVTDecoderPropertyKey_CodecType"));
            CFStringRef name = (CFStringRef)CFDictionaryGetValue(d, CFSTR("DecoderID"));
            if (!name) name = (CFStringRef)CFDictionaryGetValue(d, CFSTR("DisplayName"));
            if (!name) name = (CFStringRef)CFDictionaryGetValue(d, CFSTR("DecoderName"));
            uint32_t fourcc = 0;
            char fcc[5] = "????";
            if (ct && CFGetTypeID(ct) == CFNumberGetTypeID()) {
                CFNumberGetValue((CFNumberRef)ct, kCFNumberSInt32Type, &fourcc);
                fcc[0] = (char)((fourcc >> 24) & 0xff);
                fcc[1] = (char)((fourcc >> 16) & 0xff);
                fcc[2] = (char)((fourcc >> 8) & 0xff);
                fcc[3] = (char)(fourcc & 0xff);
                fcc[4] = '\0';
            }
            char nameb[128] = {0};
            if (name && CFGetTypeID(name) == CFStringGetTypeID()) {
                CFStringGetCString(name, nameb, sizeof(nameb), kCFStringEncodingUTF8);
            }
            if (fourcc == 'avc1' || fourcc == 'hvc1' || nameb[0] != '\0') {
                printf("  [%ld] codec=%s name=%s\n", (long)i, fcc, nameb);
            }
            if (i == 0) {
                CFStringRef desc = CFCopyDescription(d);
                if (desc) {
                    char db[512] = {0};
                    CFStringGetCString(desc, db, sizeof(db), kCFStringEncodingUTF8);
                    printf("  [sample0] %s\n", db);
                    CFRelease(desc);
                }
            }
        }
        CFRelease(list);
    }
    dlclose(h);
    return (rc == noErr) ? 0 : 3;
}
#else
int main(void) {
    printf("orin_vt_test requires macOS\n");
    return 0;
}
#endif
