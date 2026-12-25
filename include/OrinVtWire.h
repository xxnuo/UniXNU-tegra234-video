// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OrinVtWire.h - Exact macOS 27.3 VideoToolboxParavirtualizationSupport.framework ('vtpv')
 * wire protocol definitions, FigAtom framing, QuickTime ImageDescription ('=fds') parser,
 * CMSampleBuffer ('sbuf'/'sdat'/'stia') helpers, and integer-only bplist00 codec.
 *
 * Kernel-safe (-ffreestanding -mgeneral-regs-only -fno-exceptions -fno-rtti):
 *   - Zero heap allocation, zero STL, zero FP/NEON instructions.
 *   - Big-endian FigAtoms throughout; 48-byte 'vtpv' header followed by 'para' atoms.
 */
#ifndef ORIN_VT_WIRE_H
#define ORIN_VT_WIRE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace orin_vtwire {

constexpr uint32_t cc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) |
           (uint32_t(uint8_t(s[1])) << 16) |
           (uint32_t(uint8_t(s[2])) << 8)  |
            uint32_t(uint8_t(s[3]));
}

inline uint32_t be16(const uint8_t *p) {
    return (uint32_t(p[0]) << 8) | uint32_t(p[1]);
}

inline uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) |
           (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8)  |
            uint32_t(p[3]);
}

inline uint64_t be64(const uint8_t *p) {
    return (uint64_t(be32(p)) << 32) | uint64_t(be32(p + 4));
}

inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}

inline void put64(uint8_t *p, uint64_t v) {
    put32(p, uint32_t(v >> 32));
    put32(p + 4, uint32_t(v));
}

/* Message header flags & constants */
enum : uint32_t {
    FlagOneWay       = 0u,
    FlagRequest      = 1u,
    FlagHostRequest  = 2u,
    FlagReply        = 4u,
    FlagGuestReply   = 8u,
    FlagChunked      = 0x10u,
};

constexpr uint32_t HeaderBytes     = 48u;
constexpr uint32_t ProtocolVersion = 6u;

/* Well-known vtpv message FourCCs */
constexpr uint32_t MsgVtpv   = cc("vtpv");
constexpr uint32_t MsgPara   = cc("para");
constexpr uint32_t MsgDecs   = cc("decs");
constexpr uint32_t MsgEncs   = cc("encs");
constexpr uint32_t MsgAddDec = cc("+dec");
constexpr uint32_t MsgDelDec = cc("-dec");
constexpr uint32_t MsgDset   = cc("dset");
constexpr uint32_t MsgDmul   = cc("dmul");
constexpr uint32_t MsgDsup   = cc("dsup");
constexpr uint32_t MsgDcop   = cc("dcop");
constexpr uint32_t MsgDsta   = cc("dsta");
constexpr uint32_t MsgDpba   = cc("Dpba");
constexpr uint32_t MsgDbuf   = cc("Dbuf");
constexpr uint32_t MsgDfub   = cc("Dfub");
constexpr uint32_t MsgDfrm   = cc("dfrm");
constexpr uint32_t MsgDemt   = cc("Demt");
constexpr uint32_t MsgDfin   = cc("dfin");
constexpr uint32_t MsgDinv   = cc("dinv");

constexpr uint32_t MsgAddEnc = cc("+enc");
constexpr uint32_t MsgDelEnc = cc("-enc");
constexpr uint32_t MsgEset   = cc("eset");
constexpr uint32_t MsgEmul   = cc("emul");
constexpr uint32_t MsgEsup   = cc("esup");
constexpr uint32_t MsgEcop   = cc("ecop");
constexpr uint32_t MsgEpfr   = cc("epfr");
constexpr uint32_t MsgEsta   = cc("esta");
constexpr uint32_t MsgEfrm   = cc("efrm");
constexpr uint32_t MsgEcfr   = cc("ecfr");
constexpr uint32_t MsgEfin   = cc("efin");
constexpr uint32_t MsgEinv   = cc("einv");

/* Codec & pixel format FourCCs */
constexpr uint32_t CodecAvc1       = cc("avc1");
constexpr uint32_t CodecHvc1       = cc("hvc1");
constexpr uint32_t CodecHev1       = cc("hev1");
constexpr uint32_t PixFmt420v      = cc("420v"); /* 875704438: 8-bit video-range NV12 */
constexpr uint32_t PixFmt420f      = cc("420f"); /* 875704422: 8-bit full-range NV12 */
constexpr uint32_t PixFmtX420      = cc("x420"); /* 10-bit video-range P010 */
constexpr uint32_t PixFmtXf20      = cc("xf20"); /* 10-bit full-range P010 */

/* VideoToolbox OSStatus error codes */
enum : int32_t {
    VtOk                             = 0,
    VtErrPropertyNotSupported        = -12900, /* kVTPropertyNotSupportedErr */
    VtErrParameter                   = -12902, /* kVTParameterErr */
    VtErrInvalidSession              = -12903, /* kVTInvalidSessionErr */
    VtErrAllocationFailed            = -12904, /* kVTAllocationFailedErr */
    VtErrCouldNotFindVideoDecoder    = -12906, /* kVTCouldNotFindVideoDecoderErr */
    VtErrBadData                     = -12909, /* kVTVideoDecoderBadDataErr */
    VtErrUnsupportedDataFormat       = -12910, /* kVTVideoDecoderUnsupportedDataFormatErr */
    VtErrMalfunction                 = -12911, /* kVTVideoDecoderMalfunctionErr */
};

/* VTDecodeInfoFlags */
enum : uint32_t {
    VtDecodeInfoSynchronous  = 0u,
    VtDecodeInfoAsynchronous = 1u,
    VtDecodeInfoFrameDropped = 2u,
};

struct Atom {
    uint32_t       type = 0u;
    const uint8_t *body = nullptr;
    uint32_t       size = 0u;
};

/* Iterate FigAtoms in [at, end); returns false on EOF or malformed atom. */
inline bool next(const uint8_t *&at, const uint8_t *end, Atom &atom) {
    if (!at || !end || end < at || size_t(end - at) < 8u) {
        return false;
    }
    const uint32_t size = be32(at);
    if (size < 8u || size > size_t(end - at)) {
        return false;
    }
    atom.type = be32(at + 4);
    atom.body = at + 8;
    atom.size = size - 8u;
    at += size;
    return true;
}

/* Locate the first direct child atom of `type` in [body, body + size). */
inline bool find(const uint8_t *body, uint32_t size, uint32_t type, Atom &out) {
    if (!body && size > 0u) {
        return false;
    }
    const uint8_t *at = body;
    const uint8_t *end = body + size;
    Atom atom;
    while (next(at, end, atom)) {
        if (atom.type == type) {
            out = atom;
            return true;
        }
    }
    return false;
}

struct Header {
    uint32_t type     = 0u;
    uint32_t flags    = 0u;
    uint8_t  uuid[16] = {};
    uint64_t request  = 0ULL;
};

inline bool header(const uint8_t *message, uint32_t size, Header &h) {
    if (!message || size < HeaderBytes ||
        be32(message) != HeaderBytes ||
        be32(message + 4) != MsgVtpv) {
        return false;
    }
    h.type = be32(message + 8);
    h.flags = be32(message + 12);
    memcpy(h.uuid, message + 16, 16u);
    h.request = be64(message + 32);
    return true;
}

struct Param {
    uint32_t       type  = 0u;
    const uint8_t *value = nullptr;
    uint32_t       size  = 0u;
};

inline bool param(const uint8_t *message, uint32_t size, uint32_t key, Param &out) {
    if (!message || size < HeaderBytes) {
        return false;
    }
    const uint8_t *at = message;
    const uint8_t *end = message + size;
    Atom atom;
    while (next(at, end, atom)) {
        if (atom.type != MsgPara || atom.size < 8u || be32(atom.body) != key) {
            continue;
        }
        out.type = be32(atom.body + 4);
        out.value = atom.body + 8;
        out.size = atom.size - 8u;
        return true;
    }
    return false;
}

inline bool paramS64(const uint8_t *m, uint32_t n, uint32_t key, int64_t &v) {
    Param p;
    if (!param(m, n, key, p) || p.type != cc("=s64") || p.size < 8u) {
        return false;
    }
    v = int64_t(be64(p.value));
    return true;
}

inline bool paramS32(const uint8_t *m, uint32_t n, uint32_t key, int32_t &v) {
    Param p;
    if (!param(m, n, key, p) || (p.type != cc("=s32") && p.type != cc("=u32")) || p.size < 4u) {
        return false;
    }
    v = int32_t(be32(p.value));
    return true;
}

inline bool paramU32(const uint8_t *m, uint32_t n, uint32_t key, uint32_t &v) {
    Param p;
    if (!param(m, n, key, p) || (p.type != cc("=u32") && p.type != cc("=s32")) || p.size < 4u) {
        return false;
    }
    v = be32(p.value);
    return true;
}

inline bool paramUuid(const uint8_t *m, uint32_t n, uint32_t key, uint8_t out[16]) {
    Param p;
    if (!param(m, n, key, p) || p.type != cc("=uui") || p.size < 16u) {
        return false;
    }
    memcpy(out, p.value, 16u);
    return true;
}

/* ---- Integer-only bplist00 reader helpers ---- */
struct PlistMeta {
    uint32_t offsetSize = 0u;
    uint32_t refSize    = 0u;
    uint64_t objects    = 0ULL;
    uint64_t top        = 0ULL;
    uint64_t table      = 0ULL;
};

inline uint64_t plistReadBE(const uint8_t *p, uint32_t bytes) {
    uint64_t v = 0ULL;
    for (uint32_t i = 0u; i < bytes; ++i) {
        v = (v << 8) | uint64_t(p[i]);
    }
    return v;
}

inline bool plistMeta(const uint8_t *p, uint32_t n, PlistMeta &m) {
    if (!p || n < 40u || memcmp(p, "bplist00", 8u) != 0) {
        return false;
    }
    const uint8_t *trailer = p + n - 32u;
    m.offsetSize = trailer[6];
    m.refSize = trailer[7];
    m.objects = be64(trailer + 8);
    m.top = be64(trailer + 16);
    m.table = be64(trailer + 24);
    const uint64_t bodyLimit = uint64_t(n - 32u);
    return m.offsetSize >= 1u && m.offsetSize <= 8u &&
           m.refSize >= 1u && m.refSize <= 8u &&
           m.objects > 0ULL && m.top < m.objects &&
           m.objects <= bodyLimit / m.offsetSize &&
           m.table <= bodyLimit - m.objects * m.offsetSize;
}

inline bool plistObjOffset(const uint8_t *p, uint32_t n, const PlistMeta &m, uint64_t idx, uint64_t &off) {
    if (idx >= m.objects) {
        return false;
    }
    off = plistReadBE(p + m.table + idx * m.offsetSize, m.offsetSize);
    return off >= 8ULL && off < m.table && off < uint64_t(n - 32u);
}

inline bool plistLength(const uint8_t *p, uint32_t n, const PlistMeta &m,
                        uint64_t &at, uint8_t marker, uint64_t &length) {
    length = uint64_t(marker & 0x0fu);
    if (length != 0x0fULL) {
        return true;
    }
    if (at >= m.table || at >= uint64_t(n - 32u) || (p[at] & 0xf0u) != 0x10u) {
        return false;
    }
    const uint32_t shift = p[at] & 0x0fu;
    if (shift > 3u) {
        return false;
    }
    const uint32_t bytes = 1u << shift;
    if (at + 1ULL + bytes > m.table || at + 1ULL + bytes > uint64_t(n - 32u)) {
        return false;
    }
    length = plistReadBE(p + at + 1ULL, bytes);
    at += 1ULL + bytes;
    return true;
}

inline bool plistNodeString(const uint8_t *p, uint32_t n, const PlistMeta &m,
                            uint64_t off, char *out, uint32_t outSize) {
    if (!out || outSize == 0u || off >= m.table) {
        return false;
    }
    const uint8_t marker = p[off];
    if ((marker & 0xf0u) != 0x50u) {
        return false;
    }
    uint64_t at = off + 1ULL;
    uint64_t length = 0ULL;
    if (!plistLength(p, n, m, at, marker, length)) {
        return false;
    }
    if (length >= outSize || length > m.table - at) {
        return false;
    }
    memcpy(out, p + at, size_t(length));
    out[length] = '\0';
    return true;
}

inline bool plistNodeInt(const uint8_t *p, uint32_t n, const PlistMeta &m, uint64_t off, int64_t &out) {
    (void)n;
    if (off >= m.table) {
        return false;
    }
    const uint8_t marker = p[off];
    if (marker == 0x08u) { out = 0; return true; }
    if (marker == 0x09u) { out = 1; return true; }
    if ((marker & 0xf0u) == 0x10u) {
        const uint32_t shift = marker & 0x0fu;
        if (shift > 3u) return false;
        const uint32_t bytes = 1u << shift;
        if (off + 1ULL + bytes > m.table) return false;
        const uint64_t raw = plistReadBE(p + off + 1ULL, bytes);
        if (bytes == 1u) out = int64_t(uint8_t(raw));
        else if (bytes == 2u) out = int64_t(uint16_t(raw));
        else if (bytes == 4u) out = int64_t(uint32_t(raw));
        else out = int64_t(raw);
        return true;
    }
    if ((marker & 0xf0u) == 0x20u) {
        /* Pure integer IEEE-754 binary64 -> int64 decode (-mgeneral-regs-only safe) */
        const uint32_t shift = marker & 0x0fu;
        if (shift != 3u || off + 9ULL > m.table) return false;
        const uint64_t bits = be64(p + off + 1ULL);
        const int exp = int((bits >> 52) & 0x7ffu) - 1023;
        if (exp < 0) { out = 0; return true; }
        if (exp > 62) return false;
        const uint64_t mant = (bits & ((1ULL << 52) - 1ULL)) | (1ULL << 52);
        const uint64_t mag = (exp >= 52) ? (mant << (exp - 52)) : (mant >> (52 - exp));
        out = (bits >> 63) ? -int64_t(mag) : int64_t(mag);
        return true;
    }
    return false;
}

inline bool plistString(const uint8_t *p, uint32_t n, char *out, uint32_t outSize) {
    PlistMeta m;
    uint64_t off = 0ULL;
    if (!plistMeta(p, n, m) || !plistObjOffset(p, n, m, m.top, off)) {
        return false;
    }
    return plistNodeString(p, n, m, off, out, outSize);
}

inline bool plistInt(const uint8_t *p, uint32_t n, int64_t &out) {
    PlistMeta m;
    uint64_t off = 0ULL;
    if (!plistMeta(p, n, m) || !plistObjOffset(p, n, m, m.top, off)) {
        return false;
    }
    return plistNodeInt(p, n, m, off, out);
}

inline bool plistDictFind(const uint8_t *p, uint32_t n, const PlistMeta &m,
                          uint64_t dictOff, const char *key, uint64_t &outValOff) {
    if (!key || dictOff >= m.table || (p[dictOff] & 0xf0u) != 0xd0u) {
        return false;
    }
    uint64_t at = dictOff + 1ULL;
    uint64_t count = 0ULL;
    if (!plistLength(p, n, m, at, p[dictOff], count)) {
        return false;
    }
    if (count > (m.table - at) / (2ULL * m.refSize)) {
        return false;
    }
    const size_t keyLen = strlen(key);
    for (uint64_t i = 0ULL; i < count; ++i) {
        const uint64_t kRef = plistReadBE(p + at + i * m.refSize, m.refSize);
        const uint64_t vRef = plistReadBE(p + at + (count + i) * m.refSize, m.refSize);
        uint64_t kOff = 0ULL, vOff = 0ULL;
        if (!plistObjOffset(p, n, m, kRef, kOff) ||
            !plistObjOffset(p, n, m, vRef, vOff)) {
            continue;
        }
        if ((p[kOff] & 0xf0u) != 0x50u) {
            continue;
        }
        uint64_t kAt = kOff + 1ULL, kLen = 0ULL;
        if (!plistLength(p, n, m, kAt, p[kOff], kLen) || kLen > m.table - kAt) {
            continue;
        }
        if (kLen == keyLen && memcmp(p + kAt, key, keyLen) == 0) {
            outValOff = vOff;
            return true;
        }
    }
    return false;
}

inline bool plistDictBool(const uint8_t *p, uint32_t n, const char *key, bool &out) {
    PlistMeta m;
    uint64_t topOff = 0ULL, valOff = 0ULL;
    int64_t iv = 0;
    if (!plistMeta(p, n, m) ||
        !plistObjOffset(p, n, m, m.top, topOff) ||
        !plistDictFind(p, n, m, topOff, key, valOff) ||
        !plistNodeInt(p, n, m, valOff, iv)) {
        return false;
    }
    out = (iv != 0);
    return true;
}

inline bool plistArrayCount(const uint8_t *p, uint32_t n, const PlistMeta &m,
                            uint64_t arrOff, uint64_t &outCount) {
    if (arrOff >= m.table || (p[arrOff] & 0xf0u) != 0xa0u) {
        return false;
    }
    uint64_t at = arrOff + 1ULL;
    uint64_t count = 0ULL;
    if (!plistLength(p, n, m, at, p[arrOff], count) || count > (m.table - at) / m.refSize) {
        return false;
    }
    outCount = count;
    return true;
}

inline bool plistArrayItem(const uint8_t *p, uint32_t n, const PlistMeta &m,
                           uint64_t arrOff, uint64_t index, uint64_t &outItemOff) {
    if (arrOff >= m.table || (p[arrOff] & 0xf0u) != 0xa0u) {
        return false;
    }
    uint64_t at = arrOff + 1ULL;
    uint64_t count = 0ULL;
    if (!plistLength(p, n, m, at, p[arrOff], count) ||
        count > (m.table - at) / m.refSize ||
        index >= count) {
        return false;
    }
    const uint64_t ref = plistReadBE(p + at + index * m.refSize, m.refSize);
    return plistObjOffset(p, n, m, ref, outItemOff);
}

/*
 * Bottom-up binary property list (bplist00) builder:
 *   Leaves first, then Arrays/Dicts referencing child node indices.
 *   Up to 255 nodes (1-byte refs, 2-byte offsets).
 */
class Plist {
public:
    enum Kind : uint8_t { False, True, Integer, String, Data, Array, Dict };
    static constexpr int      MaxNodes = 160;
    static constexpr uint32_t MaxKids  = 320u;

    int boolean(bool v) {
        return add(v ? True : False);
    }

    int integer(int64_t v) {
        int n = add(Integer);
        if (n >= 0) nodes[n].value = v;
        return n;
    }

    int string(const char *s) {
        if (!s) return fail();
        int n = add(String);
        if (n >= 0) {
            nodes[n].bytes = reinterpret_cast<const uint8_t *>(s);
            nodes[n].length = uint32_t(strlen(s));
        }
        return n;
    }

    int data(const uint8_t *d, uint32_t length) {
        if (!d && length > 0u) return fail();
        int n = add(Data);
        if (n >= 0) {
            nodes[n].bytes = d;
            nodes[n].length = length;
        }
        return n;
    }

    int array(const int *items, uint32_t count) {
        if (count > 0u && !items) return fail();
        int n = add(Array);
        if (n < 0 || kidCount + count > MaxKids) return fail();
        nodes[n].first = uint16_t(kidCount);
        nodes[n].count = uint16_t(count);
        for (uint32_t i = 0u; i < count; ++i) {
            if (items[i] < 0 || items[i] >= nodeCount) return fail();
            kids[kidCount++] = int16_t(items[i]);
        }
        return n;
    }

    int dict(const int *keys, const int *values, uint32_t count) {
        if (count > 0u && (!keys || !values)) return fail();
        int n = add(Dict);
        if (n < 0 || kidCount + 2u * count > MaxKids) return fail();
        nodes[n].first = uint16_t(kidCount);
        nodes[n].count = uint16_t(count);
        for (uint32_t i = 0u; i < count; ++i) {
            if (keys[i] < 0 || keys[i] >= nodeCount) return fail();
            kids[kidCount++] = int16_t(keys[i]);
        }
        for (uint32_t i = 0u; i < count; ++i) {
            if (values[i] < 0 || values[i] >= nodeCount) return fail();
            kids[kidCount++] = int16_t(values[i]);
        }
        return n;
    }

    bool ok() const {
        return !failed && nodeCount > 0;
    }

    uint32_t write(int top, uint8_t *out, uint32_t capacity) const {
        if (!out || failed || top < 0 || top >= nodeCount || nodeCount > 255) {
            return 0u;
        }
        uint32_t at = 0u;
        uint32_t offsets[MaxNodes] = {};
        auto put = [&](const void *src, uint32_t n) {
            if (n > 0u && at <= capacity && n <= capacity - at) {
                memcpy(out + at, src, n);
            }
            at += n;
        };
        auto byte = [&](uint8_t b) { put(&b, 1u); };
        auto marker = [&](uint8_t high, uint32_t count) {
            if (count < 15u) {
                byte(uint8_t(high | count));
                return;
            }
            byte(uint8_t(high | 0x0fu));
            if (count < 256u) {
                byte(0x10u);
                byte(uint8_t(count));
            } else {
                byte(0x11u);
                byte(uint8_t(count >> 8));
                byte(uint8_t(count));
            }
        };

        put("bplist00", 8u);
        for (int i = 0; i < nodeCount; ++i) {
            offsets[i] = at;
            const Node &node = nodes[i];
            switch (node.kind) {
            case False:
                byte(0x08u);
                break;
            case True:
                byte(0x09u);
                break;
            case Integer: {
                uint8_t v[8];
                put64(v, uint64_t(node.value));
                byte(0x13u);
                put(v, 8u);
                break;
            }
            case String:
                marker(0x50u, node.length);
                put(node.bytes, node.length);
                break;
            case Data:
                marker(0x40u, node.length);
                put(node.bytes, node.length);
                break;
            case Array:
                marker(0xa0u, node.count);
                for (uint32_t k = 0u; k < node.count; ++k) {
                    byte(uint8_t(kids[node.first + k]));
                }
                break;
            case Dict:
                marker(0xd0u, node.count);
                for (uint32_t k = 0u; k < 2u * node.count; ++k) {
                    byte(uint8_t(kids[node.first + k]));
                }
                break;
            }
        }

        const uint32_t table = at;
        if (table > 0xffffu) {
            return 0u;
        }
        for (int i = 0; i < nodeCount; ++i) {
            byte(uint8_t(offsets[i] >> 8));
            byte(uint8_t(offsets[i]));
        }
        uint8_t trailer[32] = {};
        trailer[6] = 2u;
        trailer[7] = 1u;
        put64(trailer + 8, uint64_t(nodeCount));
        put64(trailer + 16, uint64_t(top));
        put64(trailer + 24, uint64_t(table));
        put(trailer, 32u);
        return (at <= capacity) ? at : 0u;
    }

private:
    struct Node {
        Kind           kind;
        uint16_t       first;
        uint16_t       count;
        uint32_t       length;
        int64_t        value;
        const uint8_t *bytes;
    };
    Node     nodes[MaxNodes] = {};
    int16_t  kids[MaxKids]   = {};
    int      nodeCount       = 0;
    uint32_t kidCount        = 0u;
    bool     failed          = false;

    int add(Kind kind) {
        if (nodeCount >= MaxNodes) return fail();
        nodes[nodeCount] = Node{kind, 0u, 0u, 0u, 0, nullptr};
        return nodeCount++;
    }
    int fail() {
        failed = true;
        return -1;
    }
};

/*Nested FigAtom writer (for sample buffers 'sbuf' / 'sdat' / 'stia' and QuickTime atoms). */
class AtomOut {
public:
    AtomOut(uint8_t *buffer, uint32_t capacity) : out(buffer), cap(capacity) {}

    uint32_t begin(uint32_t type) {
        const uint32_t at = len;
        uint8_t h[8] = {};
        put32(h + 4, type);
        bytes(h, 8u);
        return at;
    }

    void end(uint32_t at) {
        if (good && at + 4u <= len) {
            put32(out + at, len - at);
        }
    }

    void leaf(uint32_t type, const void *data, uint32_t n) {
        const uint32_t at = begin(type);
        bytes(data, n);
        end(at);
    }

    void bytes(const void *data, uint32_t n) {
        if (!good || !out || n > cap - len || (n > 0u && !data)) {
            good = false;
            return;
        }
        if (n > 0u) {
            memcpy(out + len, data, n);
            len += n;
        }
    }

    bool ok() const { return good; }
    uint32_t size() const { return len; }

private:
    uint8_t *out;
    uint32_t cap;
    uint32_t len  = 0u;
    bool     good = true;
};

/* Top-level vtpv message builder: 48-byte 'vtpv' header + 'para' atoms. */
class Writer {
public:
    Writer(uint8_t *buffer, uint32_t capacity) : out(buffer), cap(capacity) {}

    void header(uint32_t type, uint32_t flags, const uint8_t *uuid, uint64_t request) {
        uint8_t h[HeaderBytes] = {};
        put32(h, HeaderBytes);
        put32(h + 4, MsgVtpv);
        put32(h + 8, type);
        put32(h + 12, flags);
        if (uuid) {
            memcpy(h + 16, uuid, 16u);
        }
        put64(h + 32, request);
        bytes(h, HeaderBytes);
    }

    void s32(uint32_t key, int32_t v) {
        uint8_t b[4];
        put32(b, uint32_t(v));
        para(key, cc("=s32"), b, 4u);
    }

    void u32(uint32_t key, uint32_t v) {
        uint8_t b[4];
        put32(b, v);
        para(key, cc("=u32"), b, 4u);
    }

    void s64(uint32_t key, int64_t v) {
        uint8_t b[8];
        put64(b, uint64_t(v));
        para(key, cc("=s64"), b, 8u);
    }

    void uuid(uint32_t key, const uint8_t *u) {
        para(key, cc("=uui"), u, 16u);
    }

    void uuids(uint32_t key, const uint8_t *u, uint32_t count) {
        if (count > (0xffffffffu - 16u) / 16u) {
            good = false;
            return;
        }
        para(key, cc("=uu+"), u, 16u * count);
    }

    void data(uint32_t key, const uint8_t *d, uint32_t n) {
        para(key, cc("=dat"), d, n);
    }

    void fds(uint32_t key, const uint8_t *d, uint32_t n) {
        para(key, cc("=fds"), d, n);
    }

    void sbf(uint32_t key, const uint8_t *d, uint32_t n) {
        para(key, cc("=sbf"), d, n);
    }

    void plist(uint32_t key, const Plist &p, int top) {
        uint8_t prefix[16];
        const uint32_t start = len;
        put32(prefix, 0u);
        put32(prefix + 4, MsgPara);
        put32(prefix + 8, key);
        put32(prefix + 12, cc("=pls"));
        bytes(prefix, 16u);
        if (!good) {
            return;
        }
        const uint32_t written = p.write(top, out + len, cap - len);
        if (written == 0u) {
            good = false;
            return;
        }
        len += written;
        put32(out + start, len - start);
    }

    bool ok() const { return good; }
    uint32_t size() const { return len; }

private:
    uint8_t *out;
    uint32_t cap;
    uint32_t len  = 0u;
    bool     good = true;

    void bytes(const void *src, uint32_t n) {
        if (!good || !out || n > cap - len || (n > 0u && !src)) {
            good = false;
            return;
        }
        if (n > 0u) {
            memcpy(out + len, src, n);
            len += n;
        }
    }

    void para(uint32_t key, uint32_t type, const uint8_t *value, uint32_t n) {
        if (n > 0xffffffffu - 16u) {
            good = false;
            return;
        }
        uint8_t prefix[16];
        put32(prefix, 16u + n);
        put32(prefix + 4, MsgPara);
        put32(prefix + 8, key);
        put32(prefix + 12, type);
        bytes(prefix, 16u);
        bytes(value, n);
    }
};

/* QuickTime video ImageDescription ('=fds'): 86-byte header followed by extension atoms ('avcC', 'hvcC'). */
struct ImageDescription {
    uint32_t       codec          = 0u;
    uint32_t       width          = 0u;
    uint32_t       height         = 0u;
    const uint8_t *extensions     = nullptr;
    uint32_t       extensionsSize = 0u;
};

inline bool imageDescription(const uint8_t *p, uint32_t n, ImageDescription &d) {
    if (!p || n < 86u) {
        return false;
    }
    const uint32_t size = be32(p);
    if (size < 86u || size > n) {
        return false;
    }
    d.codec = be32(p + 4);
    d.width = be16(p + 32);
    d.height = be16(p + 34);
    d.extensions = p + 86;
    d.extensionsSize = size - 86u;
    return true;
}

/* Extract PTS in microseconds from CMSampleTimingInfo ('stia' inside 'sbuf'); -1 if unavailable. */
inline int64_t presentationUs(const Atom &sbuf) {
    Atom stia;
    if (!find(sbuf.body, sbuf.size, cc("stia"), stia) || stia.size < 48u) {
        return -1;
    }
    int64_t value = 0;
    int32_t timescale = 0;
    uint32_t flags = 0u;
    memcpy(&value, stia.body + 24, 8u);
    memcpy(&timescale, stia.body + 32, 4u);
    memcpy(&flags, stia.body + 36, 4u);
    if ((flags & 1u) == 0u || timescale <= 0 || value < 0) {
        return -1;
    }
    return (value / timescale) * 1000000LL + ((value % timescale) * 1000000LL) / timescale;
}

} // namespace orin_vtwire

#endif /* ORIN_VT_WIRE_H */
