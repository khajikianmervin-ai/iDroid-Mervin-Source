// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Unity Metal + Adreno 840 runtime compatibility PoC for iDroid (reims-vgpu / metal2vulkan).
 *
 * Verified on Muse Dash (musedash.app) running on Xiaomi Android with Qualcomm Adreno 840 (5143:44050a31):
 *   1. Converts Apple's internal MTLCompilerService MTLAIR (v1) shader archive blobs into standard
 *      MTLB containers in -[RgfxMetalDevice newLibraryWithData:error:], resolving Container(BadMagic).
 *   2. Strips unsupported Depth32Float (252) + Stencil8 (253) combinations on render pipeline
 *      descriptors and depth-stencil states, resolving Unsupported(RenderPipeline { kind: DepthStencilFormats }).
 *   3. Avoids Qualcomm Adreno 840 vkQueueSubmit2 (ERROR_DEVICE_LOST) triggered by Unity's color-less
 *      depth-only render pass (colorAttachments[0].texture == nil, depthAttachment = Depth32Float) by
 *      substituting a 1x1 BGRA8Unorm dummy color target (DontCare/DontCare) and stripping depth/stencil,
 *      with command-buffer completion serialization.
 *   4. Optional AVAudioSession category override (SoloAmbient -> Playback) so Unity iOS games remain
 *      audible even when Android ringer mode is Silent/Vibrate (mapped to the iOS silent switch).
 */

#include <stdint.h>
#include <stddef.h>

typedef unsigned char BOOL;
typedef struct objc_class *Class;
typedef struct objc_object *id;
typedef struct objc_selector *SEL;
typedef struct objc_method *Method;
typedef void (*IMP)(void);

extern Class objc_getClass(const char *name);
extern SEL sel_registerName(const char *str);
extern Method class_getInstanceMethod(Class cls, SEL name);
extern IMP method_setImplementation(Method m, IMP imp);
extern id objc_msgSend(id self, SEL op, ...);
extern void _dyld_register_func_for_add_image(void (*func)(const void *mh, intptr_t vmaddr_slide));
extern void *malloc(size_t size);
extern void free(void *ptr);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *b, int c, size_t len);
extern id dispatch_data_create(const void *buffer, size_t size, void *queue, void *destructor);

static size_t str_len(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static void hook_method(Class cls, const char *name, IMP new_imp, IMP *out_orig) {
    Method m = class_getInstanceMethod(cls, sel_registerName(name));
    if (m) *out_orig = method_setImplementation(m, new_imp);
}

/* ==================== Minimal SHA-256 for MTLB HASH tag ==================== */

static const uint32_t kSha256K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t h[8], const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256_compute(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    size_t i = 0;
    while (i + 64 <= len) { sha256_block(h, data + i); i += 64; }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - i;
    if (rem) memcpy(tail, data + i, rem);
    tail[rem] = 0x80;
    size_t pad_len = (rem < 56) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) tail[pad_len - 1 - k] = (uint8_t)(bits >> (k * 8));
    sha256_block(h, tail);
    if (pad_len == 128) sha256_block(h, tail + 64);
    for (int k = 0; k < 8; k++) {
        out[k * 4]     = (uint8_t)(h[k] >> 24);
        out[k * 4 + 1] = (uint8_t)(h[k] >> 16);
        out[k * 4 + 2] = (uint8_t)(h[k] >> 8);
        out[k * 4 + 3] = (uint8_t)(h[k]);
    }
}

/* ==================== 1. MTLAIR (v1) -> MTLB Converter ==================== */

static inline uint32_t rd_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void wr_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wr_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static id convert_mtlair_to_mtlb(const uint8_t *src, size_t src_len) {
    if (src_len < 0x74 || rd_u32(src) != 1) return 0;

    uint32_t sec1_off = rd_u32(src + 0x10);
    uint32_t sec1_len = rd_u32(src + 0x14);
    uint32_t bc_sec_off = rd_u32(src + 0x28);
    uint32_t bc_sec_len = rd_u32(src + 0x2c);
    if ((uint64_t)sec1_off + sec1_len > src_len || (uint64_t)bc_sec_off + bc_sec_len > src_len) return 0;
    if (sec1_len < 0x14) return 0;

    uint32_t count = rd_u32(src + sec1_off + 8);
    if (count == 0 || count > 64) return 0;

    typedef struct {
        const char *name;
        uint8_t ftype;
        const uint8_t *bc;
        uint32_t bc_len;
    } FnRec;
    FnRec fns[64];

    size_t pos = sec1_off + 0x0c;
    size_t sec1_end = sec1_off + sec1_len;
    size_t total_bc = 0;
    size_t total_entries = 0;

    for (uint32_t i = 0; i < count; i++) {
        if (pos + 0x1c >= sec1_end) return 0;
        uint64_t ftype = rd_u64(src + pos);
        uint64_t bc_rel = rd_u64(src + pos + 16);
        uint32_t marker = rd_u32(src + pos + 24);
        if (marker != 0xfc) return 0;

        const char *name = (const char *)(src + pos + 28);
        size_t max_n = sec1_end - (pos + 28);
        size_t nlen = 0;
        while (nlen < max_n && name[nlen]) nlen++;
        if (nlen >= max_n) return 0;
        pos += 28 + nlen + 1;

        uint64_t abs_bc = (uint64_t)bc_sec_off + bc_rel;
        if (abs_bc + 8 > src_len) return 0;
        uint32_t blen = rd_u32(src + abs_bc);
        if (abs_bc + 4 + blen > src_len) return 0;
        const uint8_t *bc_ptr = src + abs_bc + 4;
        /* LLVM bitcode wrapper magic: 0x0b17c0de */
        if (!(bc_ptr[0] == 0xde && bc_ptr[1] == 0xc0 && bc_ptr[2] == 0x17 && bc_ptr[3] == 0x0b)) return 0;

        fns[i].name = name;
        fns[i].ftype = (uint8_t)ftype;
        fns[i].bc = bc_ptr;
        fns[i].bc_len = blen;
        total_bc += blen;
        total_entries += 4 + (6 + nlen + 1) + 7 + 38 + 30 + 14 + 14 + 4;
    }

    size_t fl_off = 0x58;
    size_t fl_sz = total_entries;
    size_t pub_off = fl_off + 4 + fl_sz + 4;
    size_t pub_sz = (size_t)count * 8;
    size_t priv_off = pub_off + pub_sz;
    size_t priv_sz = (size_t)count * 8;
    size_t bc_off = priv_off + priv_sz;
    size_t file_sz = bc_off + total_bc;

    uint8_t *out = (uint8_t *)malloc(file_sz);
    if (!out) return 0;

    out[0] = 'M'; out[1] = 'T'; out[2] = 'L'; out[3] = 'B';
    wr_u16(out + 4, 1);
    wr_u16(out + 6, 2);
    wr_u16(out + 8, 9);
    out[10] = 0;
    out[11] = 0x82;
    wr_u16(out + 12, 0x1b);
    wr_u16(out + 14, 2);
    wr_u64(out + 0x10, file_sz);
    wr_u64(out + 0x18, fl_off);
    wr_u64(out + 0x20, fl_sz);
    wr_u64(out + 0x28, pub_off);
    wr_u64(out + 0x30, pub_sz);
    wr_u64(out + 0x38, priv_off);
    wr_u64(out + 0x40, priv_sz);
    wr_u64(out + 0x48, bc_off);
    wr_u64(out + 0x50, total_bc);

    uint8_t *wp = out + fl_off;
    wr_u32(wp, count); wp += 4;
    uint64_t cur_bc = 0;

    for (uint32_t i = 0; i < count; i++) {
        size_t nlen = str_len(fns[i].name) + 1;
        uint32_t esz = (uint32_t)(4 + (6 + nlen) + 7 + 38 + 30 + 14 + 14 + 4);
        wr_u32(wp, esz); wp += 4;
        memcpy(wp, "NAME", 4); wr_u16(wp + 4, (uint16_t)nlen); memcpy(wp + 6, fns[i].name, nlen); wp += 6 + nlen;
        memcpy(wp, "TYPE", 4); wr_u16(wp + 4, 1); wp[6] = fns[i].ftype; wp += 7;
        memcpy(wp, "HASH", 4); wr_u16(wp + 4, 32); sha256_compute(fns[i].bc, fns[i].bc_len, wp + 6); wp += 38;
        memcpy(wp, "OFFT", 4); wr_u16(wp + 4, 24);
        wr_u64(wp + 6, (uint64_t)i * 8);
        wr_u64(wp + 14, (uint64_t)i * 8);
        wr_u64(wp + 22, cur_bc); wp += 30;
        memcpy(wp, "VERS", 4); wr_u16(wp + 4, 8);
        wr_u16(wp + 6, 2); wr_u16(wp + 8, 9); wr_u16(wp + 10, 4); wr_u16(wp + 12, 1); wp += 14;
        memcpy(wp, "MDSZ", 4); wr_u16(wp + 4, 8); wr_u64(wp + 6, fns[i].bc_len); wp += 14;
        memcpy(wp, "ENDT", 4); wp += 4;

        uint8_t *pp = out + pub_off + i * 8;
        wr_u32(pp, 8); memcpy(pp + 4, "ENDT", 4);
        uint8_t *rp = out + priv_off + i * 8;
        wr_u32(rp, 8); memcpy(rp + 4, "ENDT", 4);
        memcpy(out + bc_off + cur_bc, fns[i].bc, fns[i].bc_len);
        cur_bc += fns[i].bc_len;
    }
    memcpy(wp, "ENDT", 4);

    id dd = dispatch_data_create(out, file_sz, 0, 0);
    free(out);
    return dd;
}

static IMP orig_newLibWithData = 0;
static id hook_newLibWithData(id self, SEL _cmd, id data, id *err) {
    id use_data = data;
    if (data) {
        uint64_t len = ((uint64_t (*)(id, SEL))objc_msgSend)(data, sel_registerName("length"));
        const uint8_t *bytes = ((const uint8_t *(*)(id, SEL))objc_msgSend)(data, sel_registerName("bytes"));
        if (bytes && len >= 0x74 &&
            !(bytes[0] == 'M' && bytes[1] == 'T' && bytes[2] == 'L' && bytes[3] == 'B') &&
            rd_u32(bytes) == 1) {
            id mtlb = convert_mtlair_to_mtlb(bytes, (size_t)len);
            if (mtlb) use_data = mtlb;
        }
    }
    return orig_newLibWithData ? ((id (*)(id, SEL, id, id *))orig_newLibWithData)(self, _cmd, use_data, err) : 0;
}

/* ==================== 2 & 3. DepthStencil + Adreno 840 Depth-Only Pass ==================== */

static IMP orig_newDepthStencil = 0;
static id hook_newDepthStencil(id self, SEL _cmd, id desc) {
    id use_desc = desc;
    if (desc) {
        id d2 = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("copy"));
        if (d2) {
            ((void (*)(id, SEL, id))objc_msgSend)(d2, sel_registerName("setFrontFaceStencil:"), 0);
            ((void (*)(id, SEL, id))objc_msgSend)(d2, sel_registerName("setBackFaceStencil:"), 0);
            ((void (*)(id, SEL, uint64_t))objc_msgSend)(d2, sel_registerName("setDepthCompareFunction:"), 7);
            ((void (*)(id, SEL, BOOL))objc_msgSend)(d2, sel_registerName("setDepthWriteEnabled:"), 0);
            use_desc = d2;
        }
    }
    return orig_newDepthStencil ? ((id (*)(id, SEL, id))orig_newDepthStencil)(self, _cmd, use_desc) : 0;
}

static id fix_pso_depth_stencil(id desc) {
    if (!desc) return desc;
    uint64_t c0fmt = 0;
    id catts = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("colorAttachments"));
    if (catts) {
        id c0 = ((id (*)(id, SEL, uint64_t))objc_msgSend)(catts, sel_registerName("objectAtIndexedSubscript:"), 0);
        if (c0) c0fmt = ((uint64_t (*)(id, SEL))objc_msgSend)(c0, sel_registerName("pixelFormat"));
    }
    uint64_t dfmt = ((uint64_t (*)(id, SEL))objc_msgSend)(desc, sel_registerName("depthAttachmentPixelFormat"));
    uint64_t sfmt = ((uint64_t (*)(id, SEL))objc_msgSend)(desc, sel_registerName("stencilAttachmentPixelFormat"));
    if (sfmt != 0 || (c0fmt != 0 && dfmt != 0)) {
        id d2 = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("copy"));
        if (d2) {
            if (sfmt != 0) ((void (*)(id, SEL, uint64_t))objc_msgSend)(d2, sel_registerName("setStencilAttachmentPixelFormat:"), 0);
            if (c0fmt != 0 && dfmt != 0) ((void (*)(id, SEL, uint64_t))objc_msgSend)(d2, sel_registerName("setDepthAttachmentPixelFormat:"), 0);
            return d2;
        }
    }
    return desc;
}

static IMP orig_newRenderPSO = 0;
static id hook_newRenderPSO(id self, SEL _cmd, id desc, id *err) {
    id use_desc = fix_pso_depth_stencil(desc);
    return orig_newRenderPSO ? ((id (*)(id, SEL, id, id *))orig_newRenderPSO)(self, _cmd, use_desc, err) : 0;
}

static IMP orig_newRenderPSOOpts = 0;
static id hook_newRenderPSOOpts(id self, SEL _cmd, id desc, uint64_t opts, id *refl, id *err) {
    id use_desc = fix_pso_depth_stencil(desc);
    return orig_newRenderPSOOpts ? ((id (*)(id, SEL, id, uint64_t, id *, id *))orig_newRenderPSOOpts)(self, _cmd, use_desc, opts, refl, err) : 0;
}

static id g_dummy_rt = 0;
static id get_dummy_rt(id cmdBuf) {
    if (g_dummy_rt) return g_dummy_rt;
    id dev = cmdBuf ? ((id (*)(id, SEL))objc_msgSend)(cmdBuf, sel_registerName("device")) : 0;
    Class tdCls = objc_getClass("MTLTextureDescriptor");
    if (!dev || !tdCls) return 0;
    id td = ((id (*)(id, SEL, uint64_t, uint64_t, uint64_t, BOOL))objc_msgSend)(
        (id)tdCls, sel_registerName("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
        80 /* MTLPixelFormatBGRA8Unorm */, 1, 1, 0);
    if (!td) return 0;
    ((void (*)(id, SEL, uint64_t))objc_msgSend)(td, sel_registerName("setUsage:"), 4 /* RenderTarget */);
    ((void (*)(id, SEL, uint64_t))objc_msgSend)(td, sel_registerName("setStorageMode:"), 2 /* Private */);
    g_dummy_rt = ((id (*)(id, SEL, id))objc_msgSend)(dev, sel_registerName("newTextureWithDescriptor:"), td);
    return g_dummy_rt;
}

static IMP orig_renderCmdEncoder = 0;
static id hook_renderCmdEncoder(id self, SEL _cmd, id desc) {
    id use_desc = desc;
    if (desc) {
        id catts = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("colorAttachments"));
        id c0 = catts ? ((id (*)(id, SEL, uint64_t))objc_msgSend)(catts, sel_registerName("objectAtIndexedSubscript:"), 0) : 0;
        id c0tex = c0 ? ((id (*)(id, SEL))objc_msgSend)(c0, sel_registerName("texture")) : 0;
        id datt = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("depthAttachment"));
        id satt = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("stencilAttachment"));
        id dtex = datt ? ((id (*)(id, SEL))objc_msgSend)(datt, sel_registerName("texture")) : 0;
        id stex = satt ? ((id (*)(id, SEL))objc_msgSend)(satt, sel_registerName("texture")) : 0;
        if (stex || dtex) {
            id d2 = ((id (*)(id, SEL))objc_msgSend)(desc, sel_registerName("copy"));
            if (d2) {
                if (!c0tex) {
                    /* Adreno 840 workaround: avoid color-less depth-only render pass */
                    id drt = get_dummy_rt(self);
                    id catts2 = ((id (*)(id, SEL))objc_msgSend)(d2, sel_registerName("colorAttachments"));
                    id c0_2 = catts2 ? ((id (*)(id, SEL, uint64_t))objc_msgSend)(catts2, sel_registerName("objectAtIndexedSubscript:"), 0) : 0;
                    if (drt && c0_2) {
                        ((void (*)(id, SEL, id))objc_msgSend)(c0_2, sel_registerName("setTexture:"), drt);
                        ((void (*)(id, SEL, uint64_t))objc_msgSend)(c0_2, sel_registerName("setLoadAction:"), 0);
                        ((void (*)(id, SEL, uint64_t))objc_msgSend)(c0_2, sel_registerName("setStoreAction:"), 0);
                    }
                }
                if (stex) {
                    id satt2 = ((id (*)(id, SEL))objc_msgSend)(d2, sel_registerName("stencilAttachment"));
                    if (satt2) ((void (*)(id, SEL, id))objc_msgSend)(satt2, sel_registerName("setTexture:"), 0);
                }
                if (dtex) {
                    id datt2 = ((id (*)(id, SEL))objc_msgSend)(d2, sel_registerName("depthAttachment"));
                    if (datt2) ((void (*)(id, SEL, id))objc_msgSend)(datt2, sel_registerName("setTexture:"), 0);
                }
                use_desc = d2;
            }
        }
    }
    return orig_renderCmdEncoder ? ((id (*)(id, SEL, id))orig_renderCmdEncoder)(self, _cmd, use_desc) : 0;
}

static IMP orig_cmdCommit = 0;
static void hook_cmdCommit(id self, SEL _cmd) {
    if (orig_cmdCommit) ((void (*)(id, SEL))orig_cmdCommit)(self, _cmd);
    ((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("waitUntilCompleted"));
}

/* ==================== 4. Optional AVAudioSession Playback Override ==================== */

static id get_playback_category(void) {
    Class nsstrCls = objc_getClass("NSString");
    if (!nsstrCls) return 0;
    return ((id (*)(id, SEL, const char *))objc_msgSend)(
        (id)nsstrCls, sel_registerName("stringWithUTF8String:"), "AVAudioSessionCategoryPlayback");
}

static IMP orig_av_setCat1 = 0, orig_av_setCat2 = 0, orig_av_setCat3 = 0;
static BOOL hook_av_setCat1(id self, SEL _cmd, id cat, id *err) {
    id pb = get_playback_category();
    return orig_av_setCat1 ? ((BOOL (*)(id, SEL, id, id *))orig_av_setCat1)(self, _cmd, pb ? pb : cat, err) : 0;
}
static BOOL hook_av_setCat2(id self, SEL _cmd, id cat, uint64_t opts, id *err) {
    id pb = get_playback_category();
    return orig_av_setCat2 ? ((BOOL (*)(id, SEL, id, uint64_t, id *))orig_av_setCat2)(self, _cmd, pb ? pb : cat, opts, err) : 0;
}
static BOOL hook_av_setCat3(id self, SEL _cmd, id cat, id mode, uint64_t opts, id *err) {
    id pb = get_playback_category();
    return orig_av_setCat3 ? ((BOOL (*)(id, SEL, id, id, uint64_t, id *))orig_av_setCat3)(self, _cmd, pb ? pb : cat, mode, opts, err) : 0;
}

/* ==================== Hook Registration ==================== */

static int g_patched_dev = 0, g_patched_cmd = 0, g_patched_av = 0;

static void patch_classes(void) {
    if (!g_patched_dev) {
        Class cls = objc_getClass("RgfxMetalDevice");
        if (cls) {
            g_patched_dev = 1;
            hook_method(cls, "newLibraryWithData:error:", (IMP)hook_newLibWithData, &orig_newLibWithData);
            hook_method(cls, "newRenderPipelineStateWithDescriptor:error:", (IMP)hook_newRenderPSO, &orig_newRenderPSO);
            hook_method(cls, "newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)hook_newRenderPSOOpts, &orig_newRenderPSOOpts);
            hook_method(cls, "newDepthStencilStateWithDescriptor:", (IMP)hook_newDepthStencil, &orig_newDepthStencil);
        }
    }
    if (!g_patched_cmd) {
        Class cls = objc_getClass("RgfxCmdBuffer");
        if (cls) {
            g_patched_cmd = 1;
            hook_method(cls, "renderCommandEncoderWithDescriptor:", (IMP)hook_renderCmdEncoder, &orig_renderCmdEncoder);
            hook_method(cls, "commit", (IMP)hook_cmdCommit, &orig_cmdCommit);
        }
    }
    if (!g_patched_av) {
        Class cls = objc_getClass("AVAudioSession");
        if (cls) {
            g_patched_av = 1;
            hook_method(cls, "setCategory:error:", (IMP)hook_av_setCat1, &orig_av_setCat1);
            hook_method(cls, "setCategory:withOptions:error:", (IMP)hook_av_setCat2, &orig_av_setCat2);
            hook_method(cls, "setCategory:mode:options:error:", (IMP)hook_av_setCat3, &orig_av_setCat3);
        }
    }
}

static void on_image_added(const void *mh, intptr_t slide) {
    (void)mh;
    (void)slide;
    patch_classes();
}

__attribute__((constructor))
static void unity_metal_compat_init(void) {
    patch_classes();
    _dyld_register_func_for_add_image(on_image_added);
}
