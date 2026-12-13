// img_runtime.cpp — in-memory image decode/encode for card artwork.
//
// Decode: WebP (libwebp) + PNG/JPG (stb_image; the STB_IMAGE_IMPLEMENTATION
//   lives in gltf_runtime.cpp, we only use the declarations here).
// Encode: WebP lossless / lossy (libwebp).
//
// All functions operate on AIML buffers and need NO GL context (headless-safe).
// The browser (WASM) decodes WebP natively via createImageBitmap and encodes
// via Canvas, so these are native-only; WASM gets no-op stubs.

#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "img_runtime.h"
#include <array>
#include <cstdint>
#include <cstddef>
#ifndef __EMSCRIPTEN__
#include <stb/stb_image.h>          // declarations only (impl in gltf_runtime.cpp)
#include <zlib.h>
#include <vector>
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb/stb_image_resize.h>   // impl owned here (no other TU defines it)
#include <webp/decode.h>
#include <webp/encode.h>
#endif

// AIML buffer layout (shared, single compiler): { i32 size, cap, rIdx, wIdx; i8* data }
namespace {
struct AimlImgBuf { int32_t size; int32_t cap; int32_t rIdx; int32_t wIdx; char* data; };
}  // namespace

#ifdef __EMSCRIPTEN__

extern "C" {
int64_t aiml_img_decode(void*, const void*, int32_t) { return 0; }
int32_t aiml_img_encode_webp(void*, const void*, int32_t, int32_t, int32_t, int32_t) { return 0; }
int32_t aiml_img_encode_png(void*, const void*, int32_t, int32_t, int32_t) { return 0; }
int32_t aiml_img_resize_crop(void*, const void*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, float, float) { return 0; }
}

#else // ─── native ───────────────────────────────────────────────────────────


extern "C" {

// Decode PNG/JPG/WebP bytes into dst as tightly-packed RGBA (w*h*4).
// Returns ((int64)w << 32) | (uint32)h, or 0 on failure.  dst must be
// pre-allocated; if it cannot hold w*h*4 bytes the decode is rejected.
int64_t aiml_img_decode(void* dst_buf, const void* src_data, int32_t src_len) {
    if (dst_buf == nullptr || src_data == nullptr || src_len <= 0) { return 0; }
    AimlImgBuf* const dst = static_cast<AimlImgBuf*>(dst_buf);
    if (dst->data == nullptr || dst->cap <= 0) { return 0; }

    int32_t w = 0;
    int32_t h = 0;
    uint8_t* rgba = nullptr;
    const bool is_webp = (src_len >= 12 &&
        aiml::rt::mem_compare(src_data, "RIFF", 4) == 0 &&
        aiml::rt::mem_compare(&static_cast<const char*>(src_data)[8], "WEBP", 4) == 0);
    if (is_webp) {
        rgba = WebPDecodeRGBA(static_cast<const uint8_t*>(src_data), static_cast<size_t>(src_len), &w, &h);
    } else {
        int32_t ch = 0;
        // Top-down, as the caller's pixel buffer expects.  Stated, not
        // assumed: stb's flip flag is global (see gl_runtime).
        stbi_set_flip_vertically_on_load(0);
        rgba = stbi_load_from_memory(static_cast<const stbi_uc*>(src_data), src_len, &w, &h, &ch, 4);
    }
    if (rgba == nullptr) { return 0; }

    const int64_t need = static_cast<int64_t>(w) * static_cast<int64_t>(h) * 4;
    if (need <= 0 || need > static_cast<int64_t>(dst->cap)) {
        if (is_webp) { WebPFree(rgba); } else { stbi_image_free(rgba); }
        return 0;
    }
    aiml::rt::mem_copy(dst->data, rgba, static_cast<size_t>(need));
    dst->size = static_cast<int32_t>(need); dst->wIdx = static_cast<int32_t>(need); dst->rIdx = 0;
    if (is_webp) { WebPFree(rgba); } else { stbi_image_free(rgba); }
    return (static_cast<int64_t>(w) << 32) | static_cast<int64_t>(static_cast<uint32_t>(h));
}

// Encode tightly-packed RGBA (w*h*4 bytes) to WebP into dst.
// quality < 0  → lossless;  0..100 → lossy quality.  Returns encoded byte
// count, or 0 on failure.  dst must be pre-allocated large enough.
int32_t aiml_img_encode_webp(void* dst_buf, const void* src_data, int32_t src_len,
                             int32_t width, int32_t height, int32_t quality) {
    if (dst_buf == nullptr || src_data == nullptr) { return 0; }
    AimlImgBuf* const dst = static_cast<AimlImgBuf*>(dst_buf);
    if (dst->data == nullptr || dst->cap <= 0) { return 0; }
    if (width <= 0 || height <= 0) { return 0; }
    if (static_cast<int64_t>(width) * static_cast<int64_t>(height) * 4 > static_cast<int64_t>(src_len)) { return 0; }

    uint8_t* out = nullptr;
    size_t n = 0;
    const int32_t stride = width * 4;
    if (quality < 0) {
        n = WebPEncodeLosslessRGBA(static_cast<const uint8_t*>(src_data), width, height, stride, &out);
    }
    else {
        n = WebPEncodeRGBA(static_cast<const uint8_t*>(src_data), width, height, stride,
                           static_cast<float>(quality), &out);
    }
    if (out == nullptr || n == 0) { return 0; }
    if (static_cast<int64_t>(n) > static_cast<int64_t>(dst->cap)) { WebPFree(out); return 0; }
    aiml::rt::mem_copy(dst->data, out, n);
    dst->size = static_cast<int32_t>(n); dst->wIdx = static_cast<int32_t>(n); dst->rIdx = 0;
    WebPFree(out);
    return static_cast<int32_t>(n);
}

// Encode tightly-packed RGBA (w*h*4 bytes, rows top to bottom) as a lossless 8-bit RGBA PNG into
// dst (spec/11 encode_png): IHDR + one zlib IDAT (filter 0 per row) + IEND. Returns the byte
// count, or 0 when sizes are invalid, src is too short, dst is too small or deflate fails.
static void png_put32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

int32_t aiml_img_encode_png(void* dst_buf, const void* src_data, int32_t src_len,
                            int32_t width, int32_t height) {
    if (dst_buf == nullptr || src_data == nullptr || width <= 0 || height <= 0) { return 0; }
    AimlImgBuf* const dst = static_cast<AimlImgBuf*>(dst_buf);
    if (dst->data == nullptr || dst->cap <= 0) { return 0; }
    const int64_t row = static_cast<int64_t>(width) * 4;
    if (row * height > static_cast<int64_t>(src_len)) { return 0; }
    const int64_t raw_len = (row + 1) * height;
    if (raw_len > 0x7fffffff) { return 0; }
    std::vector<uint8_t> raw(static_cast<size_t>(raw_len));
    for (int32_t y = 0; y < height; ++y) {
        raw[static_cast<size_t>((y * (row + 1)))] = 0;
        aiml::rt::mem_copy(&raw[static_cast<size_t>((y * (row + 1) + 1))], &static_cast<const uint8_t*>(src_data)[y * row], static_cast<size_t>(row));
    }
    uLongf zlen = compressBound(static_cast<uLong>(raw_len));
    std::vector<uint8_t> z(zlen);
    if (compress2(z.data(), &zlen, raw.data(), static_cast<uLong>(raw_len), 6) != Z_OK) { return 0; }
    const int64_t total = 8 + (12 + 13) + (12 + static_cast<int64_t>(zlen)) + 12;
    if (total > static_cast<int64_t>(dst->cap)) { return 0; }
    uint8_t* out = reinterpret_cast<uint8_t*>(dst->data);
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    aiml::rt::mem_copy(out, sig, 8);
    size_t pos = 8;
    auto chunk = [&](const char* type, const uint8_t* body, uint32_t len) {
        png_put32(&out[pos], len);
        aiml::rt::mem_copy(&out[pos + 4], type, 4);
        if (len != 0) { aiml::rt::mem_copy(&out[pos + 8], body, len); }
        uLong crc = crc32(0L, &out[pos + 4], len + 4);
        png_put32(&out[pos + 8 + len], static_cast<uint32_t>(crc));
        pos += 12 + len;
    };
    std::array<uint8_t, 13> ihdr{};
    png_put32(ihdr.data(), static_cast<uint32_t>(width));
    png_put32(&ihdr[4], static_cast<uint32_t>(height));
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;   // 8-bit RGBA, no interlace
    chunk("IHDR", ihdr.data(), 13);
    chunk("IDAT", z.data(), static_cast<uint32_t>(zlen));
    chunk("IEND", nullptr, 0);
    dst->size = static_cast<int32_t>(pos); dst->wIdx = static_cast<int32_t>(pos); dst->rIdx = 0;
    return static_cast<int32_t>(pos);
}

// Resize RGBA `src` (sw×sh) to EXACTLY dw×dh into `dst`.  mode 0 = COVER-crop
// (aspect preserved, overflowing axis cropped, whole target filled); mode 1 =
// STRETCH (scale the whole image to the target, ignores aspect — may distort,
// but keeps every edge).  `panx`/`pany` in [0,1] position the crop window along
// each axis (0 = left/top edge, 0.5 = centered, 1 = right/bottom edge); they are
// ignored in stretch mode and on any axis that does not overflow.  Enforces the
// canonical artwork dimensions.  Returns dst byte count (dw*dh*4), or 0.
int32_t aiml_img_resize_crop(void* dst_buf, const void* src_data, int32_t src_len,
                             int32_t sw, int32_t sh, int32_t dw, int32_t dh, int32_t mode,
                             float32_t panx, float32_t pany) {
    if (dst_buf == nullptr || src_data == nullptr) { return 0; }
    AimlImgBuf* const dst = static_cast<AimlImgBuf*>(dst_buf);
    if (dst->data == nullptr || dst->cap <= 0) { return 0; }
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) { return 0; }
    const int64_t need = static_cast<int64_t>(dw) * dh * 4;
    if (need > static_cast<int64_t>(dst->cap)) { return 0; }
    if (static_cast<int64_t>(sw) * sh * 4 > static_cast<int64_t>(src_len)) { return 0; }
    if (panx < 0.0F) { panx = 0.0F; } if (panx > 1.0F) { panx = 1.0F; }
    if (pany < 0.0F) { pany = 0.0F; } if (pany > 1.0F) { pany = 1.0F; }

    int32_t ok{};
    if (mode == 1) {
        // STRETCH: resize the whole source to the target (no crop, may distort).
        ok = stbir_resize_uint8(static_cast<const unsigned char*>(src_data), sw, sh, sw * 4,
                                reinterpret_cast<unsigned char*>(dst->data), dw, dh, dw * 4, 4);
    } else {
        // COVER-crop: crop rectangle of the source matching the target aspect,
        // positioned by panx/pany along the overflowing axis.
        int32_t cw{};
        int32_t ch{};
        int32_t cx{};
        int32_t cy{};
        if (static_cast<int64_t>(sw) * dh > static_cast<int64_t>(sh) * dw) {   // source is wider → crop width
            ch = sh; cw = static_cast<int>((static_cast<int64_t>(sh) * dw / dh));
        } else {                                     // source is taller → crop height
            cw = sw; ch = static_cast<int>((static_cast<int64_t>(sw) * dh / dw));
        }
        if (cw <= 0) { cw = 1; }
        if (ch <= 0) { ch = 1; }
        if (cw > sw) { cw = sw; }
        if (ch > sh) { ch = sh; }
        cx = static_cast<int>((static_cast<float>((sw - cw)) * panx + 0.5F));
        cy = static_cast<int>((static_cast<float>((sh - ch)) * pany + 0.5F));
        if (cx < 0) { cx = 0; } if (cx > sw - cw) { cx = sw - cw; }
        if (cy < 0) { cy = 0; } if (cy > sh - ch) { cy = sh - ch; }
        const unsigned char* const in = static_cast<const unsigned char*>(src_data)
                                + (static_cast<size_t>(cy) * sw + cx) * 4;
        ok = stbir_resize_uint8(in, cw, ch, sw * 4,
                                reinterpret_cast<unsigned char*>(dst->data), dw, dh, dw * 4, 4);
    }
    if (ok == 0) { return 0; }
    dst->size = static_cast<int32_t>(need); dst->wIdx = static_cast<int32_t>(need); dst->rIdx = 0;
    return static_cast<int32_t>(need);
}

} // extern "C"

#endif
