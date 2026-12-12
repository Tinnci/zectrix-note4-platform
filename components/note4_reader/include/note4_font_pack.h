#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace note4::reader {

// ---------------------------------------------------------------------------
// .n4fp v1 binary format types (little-endian, zero-heap mmap-friendly)
// ---------------------------------------------------------------------------

inline constexpr uint8_t kFontPackMagic[4] = {'N', '4', 'F', 'P'};
inline constexpr uint16_t kFontPackVersion = 1;

enum class FontCompression : uint8_t {
    Raw = 0,
    Rle = 1,
    ZlibChunk = 2,
};

struct ByteSpan {
    const uint8_t* data = nullptr;
    std::size_t size = 0;
    bool empty() const { return data == nullptr || size == 0; }
};

struct FontPackHeader {
    uint16_t version = 0;
    uint16_t flags = 0;
    uint32_t total_size = 0;
    uint32_t face_count = 0;
    uint32_t crc32 = 0;
};

struct FontFaceInfo {
    uint8_t pixel_size = 0;
    uint8_t bpp = 0;  // 1 or 2
    FontCompression compression = FontCompression::Raw;
    uint8_t flags = 0;
    int8_t ascent = 0;
    int8_t descent = 0;
    uint8_t line_height = 0;
    uint8_t chunk_glyphs = 0;
    uint32_t range_count = 0;
    uint32_t glyph_count = 0;
    uint32_t ranges_offset = 0;
    uint32_t metrics_offset = 0;
    uint32_t bitmap_offset = 0;
    uint32_t bitmap_size = 0;
    uint32_t chunk_count = 0;
};

struct GlyphMetric {
    uint32_t data_offset = 0;
    uint16_t data_size = 0;
    uint8_t width = 0;
    uint8_t height = 0;
    int8_t x_offset = 0;
    int8_t y_offset = 0;
    uint8_t advance = 0;
};

// Optional decompression callback for FontCompression::ZlibChunk (e.g., ESP-IDF
// ROM tinfl_decompress_mem_to_mem or zlib uncompress).
// Returns decompressed byte count on success, or 0 on failure.
using ChunkDecompressFn = std::size_t (*)(const uint8_t* src,
                                          std::size_t src_size,
                                          uint8_t* dst,
                                          std::size_t dst_capacity,
                                          void* user_ctx);

// Zero-heap read-only view of a single face inside an mmapped .n4fp pack.
class FontFaceView {
public:
    FontFaceView() = default;
    FontFaceView(ByteSpan pack, uint8_t face_index, const FontFaceInfo& info);

    bool valid() const { return !pack_.empty() && info_.pixel_size > 0; }
    uint8_t face_index() const { return face_index_; }
    const FontFaceInfo& info() const { return info_; }

    // O(log R) binary search over contiguous CodepointRange entries.
    bool LookupMetric(uint32_t codepoint,
                      GlyphMetric* out_metric,
                      uint32_t* out_glyph_index = nullptr) const;

    // For Raw/Rle faces, returns a direct pointer into the mmapped pack.
    ByteSpan RawGlyphData(const GlyphMetric& metric) const;

    // For ZlibChunk faces, returns the compressed chunk span for chunk_index.
    ByteSpan CompressedChunk(uint32_t chunk_index) const;

    // Decodes a glyph's raw bitmap into dst (row-aligned MSB-first ink values).
    // Returns decoded byte count (0 for empty/space glyphs), or negative on error.
    int DecodeGlyph(const GlyphMetric& metric,
                    uint32_t glyph_index,
                    uint8_t* dst,
                    std::size_t dst_capacity,
                    ChunkDecompressFn decompress_fn = nullptr,
                    void* decompress_ctx = nullptr) const;

private:
    ByteSpan pack_{};
    uint8_t face_index_ = 0;
    FontFaceInfo info_{};
};

// Zero-heap parser for an mmapped .n4fp partition or memory buffer.
class FontPack {
public:
    FontPack() = default;

    // Parses and bounds-checks the header and face table with zero heap allocations.
    bool Open(const uint8_t* data, std::size_t size, bool verify_crc32 = false);
    bool Open(ByteSpan span, bool verify_crc32 = false) {
        return Open(span.data, span.size, verify_crc32);
    }

    bool valid() const { return valid_; }
    const FontPackHeader& header() const { return header_; }
    uint32_t face_count() const { return header_.face_count; }
    ByteSpan span() const { return pack_; }

    // Computes IEEE 802.3 CRC32 over bytes [32 .. total_size) and compares to header.crc32.
    bool VerifyCrc32() const;

    bool GetFaceInfo(uint32_t index, FontFaceInfo* out_info) const;
    FontFaceView GetFace(uint32_t index) const;
    FontFaceView FindFace(uint8_t pixel_size, uint8_t bpp) const;

private:
    ByteSpan pack_{};
    FontPackHeader header_{};
    bool valid_ = false;
};

// ---------------------------------------------------------------------------
// Fixed-capacity PSRAM-friendly LRU glyph cache
// ---------------------------------------------------------------------------

struct CachedGlyph {
    const uint8_t* pixels = nullptr;  // Row-aligned MSB-first ink (0=bg, max=black)
    uint16_t pixel_bytes = 0;
    uint8_t width = 0;
    uint8_t height = 0;
    int8_t x_offset = 0;
    int8_t y_offset = 0;
    uint8_t advance = 0;
    uint8_t bpp = 0;
    uint8_t row_stride = 0;
};

struct GlyphCacheStats {
    uint32_t hits = 0;
    uint32_t misses = 0;
    uint32_t evictions = 0;
    std::size_t entries = 0;
    std::size_t max_entries = 0;
    std::size_t capacity_bytes = 0;
};

class GlyphLruCache {
public:
    // Maximum single-glyph bitmap buffer (24px 2bpp max = 24 * 6 = 144 B; 256 B gives headroom).
    static constexpr std::size_t kMaxGlyphBitmapBytes = 256;

    // Allocates a single contiguous fixed-capacity backing store sized to <= byte_capacity
    // (e.g., 256 KiB - 512 KiB in PSRAM). Never reallocates after construction.
    explicit GlyphLruCache(std::size_t byte_capacity = 256 * 1024);
    ~GlyphLruCache();

    GlyphLruCache(const GlyphLruCache&) = delete;
    GlyphLruCache& operator=(const GlyphLruCache&) = delete;

    void SetDecompressor(ChunkDecompressFn fn, void* user_ctx = nullptr) {
        decompress_fn_ = fn;
        decompress_ctx_ = user_ctx;
    }

    bool valid() const { return slots_ && hash_table_ && pixel_pool_ && max_entries_ > 0; }

    // Returns pointer to cached glyph (valid until evicted by a later Get() call),
    // or nullptr if codepoint is not present in face or decode fails.
    const CachedGlyph* Get(const FontFaceView& face, uint32_t codepoint);

    void Clear();
    GlyphCacheStats stats() const;

private:
    struct Slot {
        uint64_t key = 0;
        CachedGlyph glyph{};
        int32_t prev = -1;
        int32_t next = -1;
        bool occupied = false;
    };

    static uint64_t MakeKey(uint8_t face_index, uint32_t codepoint) {
        return (static_cast<uint64_t>(face_index) << 32) | codepoint;
    }

    int32_t FindSlot(uint64_t key) const;
    void InsertHash(uint64_t key, int32_t slot_index);
    void EraseHash(uint64_t key);
    void TouchMru(int32_t slot_index);
    int32_t AllocateSlot();

    std::size_t capacity_bytes_ = 0;
    std::size_t max_entries_ = 0;
    std::size_t hash_mask_ = 0;
    std::size_t used_entries_ = 0;

    std::unique_ptr<Slot[]> slots_;
    std::unique_ptr<int32_t[]> hash_table_;
    std::unique_ptr<uint8_t[]> pixel_pool_;

    int32_t mru_head_ = -1;
    int32_t lru_tail_ = -1;

    uint32_t hits_ = 0;
    uint32_t misses_ = 0;
    uint32_t evictions_ = 0;

    ChunkDecompressFn decompress_fn_ = nullptr;
    void* decompress_ctx_ = nullptr;
};

// ---------------------------------------------------------------------------
// Low-level RLE decoder & EPD 1bpp/2bpp blitting helpers
// ---------------------------------------------------------------------------

// Decodes PackBits-style byte-RLE into dst. Returns decoded byte count, or -1 on error.
int DecodeGlyphRle(const uint8_t* src,
                   std::size_t src_size,
                   uint8_t* dst,
                   std::size_t expected_size);

// Fast 2bpp-to-1bpp thresholding helper for fast partial page turns.
// Converts a 2bpp ink glyph (0=bg, 1=light, 2=dark, 3=black) into row-aligned
// MSB-first 1bpp ink mask (1=ink, 0=bg) where ink >= ink_threshold (default 2).
// Returns bytes written, or 0 on invalid arguments.
std::size_t Threshold2BppTo1Bpp(const CachedGlyph& src_2bpp,
                                uint8_t* dst_1bpp,
                                std::size_t dst_capacity,
                                uint8_t ink_threshold = 2);

// Blits a 2bpp glyph directly onto a DisplayService::Present2Bpp() framebuffer.
// Verified SSD2683 2bpp polarity (note4_epd.cc):
//   0 = black, 1 = dark gray, 2 = light gray, 3 = white (MSB-first, 4 px/byte).
// Normal (inverted=false): dark text on white paper, darkened blend (min).
// Inverted (inverted=true): light text on dark background, lightened blend (max).
void Blit2BppToFramebuffer(const CachedGlyph& glyph_2bpp,
                           int pen_x,
                           int pen_y,
                           uint8_t* fb_2bpp,
                           int fb_width,
                           int fb_height,
                           bool inverted = false);

// Single-pass 2bpp-to-1bpp thresholded blitter onto a DisplayService::Present1Bpp()
// framebuffer (0 = black, 1 = white, MSB-first, 8 px/byte).
void Blit2BppThresholdedTo1BppFramebuffer(const CachedGlyph& glyph_2bpp,
                                          int pen_x,
                                          int pen_y,
                                          uint8_t* fb_1bpp,
                                          int fb_width,
                                          int fb_height,
                                          uint8_t ink_threshold = 2,
                                          bool inverted = false);

// Blits a 1bpp ink glyph onto a DisplayService::Present1Bpp() framebuffer
// (0 = black, 1 = white, MSB-first, 8 px/byte).
void Blit1BppToFramebuffer(const CachedGlyph& glyph_1bpp,
                           int pen_x,
                           int pen_y,
                           uint8_t* fb_1bpp,
                           int fb_width,
                           int fb_height,
                           bool inverted = false);

}  // namespace note4::reader
