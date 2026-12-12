#include "note4_font_pack.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace note4::reader {
namespace {

constexpr std::size_t kHeaderSize = 32;
constexpr std::size_t kFaceEntrySize = 40;
constexpr std::size_t kRangeEntrySize = 12;
constexpr std::size_t kMetricEntrySize = 12;
constexpr std::size_t kChunkEntrySize = 8;

inline uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t ComputeCrc32(const uint8_t* data, std::size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

inline std::size_t RowStride(uint8_t width, uint8_t bpp) {
    return (static_cast<std::size_t>(width) * bpp + 7u) / 8u;
}

inline uint64_t HashKey(uint64_t key) {
    // SplitMix64 finalizer
    key ^= key >> 30;
    key *= 0xBF58476D1CE4E5B9ULL;
    key ^= key >> 27;
    key *= 0x94D049BB133111EBULL;
    key ^= key >> 31;
    return key;
}

inline std::size_t NextPow2(std::size_t v) {
    std::size_t p = 1;
    constexpr std::size_t kMaxPow2 = (std::numeric_limits<std::size_t>::max() >> 1) + 1;
    while (p < v && p < kMaxPow2) p <<= 1;
    return p;
}

bool ParseFaceEntry(const uint8_t* p, std::size_t total_size, FontFaceInfo* out) {
    FontFaceInfo info{};
    info.pixel_size = p[0];
    info.bpp = p[1];
    const uint8_t comp = p[2];
    info.flags = p[3];
    info.ascent = static_cast<int8_t>(p[4]);
    info.descent = static_cast<int8_t>(p[5]);
    info.line_height = p[6];
    info.chunk_glyphs = p[7];
    info.range_count = ReadLe32(p + 8);
    info.glyph_count = ReadLe32(p + 12);
    info.ranges_offset = ReadLe32(p + 16);
    info.metrics_offset = ReadLe32(p + 20);
    info.bitmap_offset = ReadLe32(p + 24);
    info.bitmap_size = ReadLe32(p + 28);
    info.chunk_count = ReadLe32(p + 32);

    if (info.pixel_size == 0 || (info.bpp != 1 && info.bpp != 2) || comp > 2) {
        return false;
    }
    info.compression = static_cast<FontCompression>(comp);

    const uint64_t ranges_end =
        static_cast<uint64_t>(info.ranges_offset) +
        static_cast<uint64_t>(info.range_count) * kRangeEntrySize;
    const uint64_t metrics_end =
        static_cast<uint64_t>(info.metrics_offset) +
        static_cast<uint64_t>(info.glyph_count) * kMetricEntrySize;
    const uint64_t bitmap_end =
        static_cast<uint64_t>(info.bitmap_offset) + static_cast<uint64_t>(info.bitmap_size);

    if (ranges_end > total_size || metrics_end > total_size || bitmap_end > total_size) {
        return false;
    }
    if (info.compression == FontCompression::ZlibChunk) {
        if (info.chunk_glyphs == 0) return false;
        const uint64_t chunk_table_bytes =
            static_cast<uint64_t>(info.chunk_count) * kChunkEntrySize;
        if (chunk_table_bytes > info.bitmap_size) return false;
    }
    *out = info;
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// DecodeGlyphRle
// ---------------------------------------------------------------------------

int DecodeGlyphRle(const uint8_t* src,
                   std::size_t src_size,
                   uint8_t* dst,
                   std::size_t expected_size) {
    if (expected_size == 0) return 0;
    if (src == nullptr || dst == nullptr) return -1;

    std::size_t in_pos = 0;
    std::size_t out_pos = 0;
    while (in_pos < src_size && out_pos < expected_size) {
        const uint8_t ctrl = src[in_pos++];
        if (ctrl < 128) {
            const std::size_t count = static_cast<std::size_t>(ctrl) + 1u;
            if (in_pos + count > src_size || out_pos + count > expected_size) {
                return -1;
            }
            std::memcpy(dst + out_pos, src + in_pos, count);
            in_pos += count;
            out_pos += count;
        } else {
            const std::size_t count = static_cast<std::size_t>(ctrl - 128u) + 2u;
            if (in_pos >= src_size || out_pos + count > expected_size) {
                return -1;
            }
            const uint8_t value = src[in_pos++];
            std::memset(dst + out_pos, value, count);
            out_pos += count;
        }
    }
    return out_pos == expected_size ? static_cast<int>(out_pos) : -1;
}

// ---------------------------------------------------------------------------
// FontFaceView
// ---------------------------------------------------------------------------

FontFaceView::FontFaceView(ByteSpan pack, uint8_t face_index, const FontFaceInfo& info)
    : pack_(pack), face_index_(face_index), info_(info) {}

bool FontFaceView::LookupMetric(uint32_t codepoint,
                                GlyphMetric* out_metric,
                                uint32_t* out_glyph_index) const {
    if (!valid() || out_metric == nullptr || info_.range_count == 0) {
        return false;
    }
    const uint8_t* ranges_base = pack_.data + info_.ranges_offset;
    uint32_t lo = 0;
    uint32_t hi = info_.range_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t* rec = ranges_base + static_cast<std::size_t>(mid) * kRangeEntrySize;
        const uint32_t first_cp = ReadLe32(rec);
        const uint32_t count = ReadLe32(rec + 4);
        if (codepoint < first_cp) {
            hi = mid;
        } else if (codepoint >= first_cp + count) {
            lo = mid + 1;
        } else {
            const uint32_t first_glyph = ReadLe32(rec + 8);
            const uint32_t glyph_idx = first_glyph + (codepoint - first_cp);
            if (glyph_idx >= info_.glyph_count) {
                return false;
            }
            const uint8_t* m =
                pack_.data + info_.metrics_offset + static_cast<std::size_t>(glyph_idx) * kMetricEntrySize;
            out_metric->data_offset = ReadLe32(m);
            out_metric->data_size = ReadLe16(m + 4);
            out_metric->width = m[6];
            out_metric->height = m[7];
            out_metric->x_offset = static_cast<int8_t>(m[8]);
            out_metric->y_offset = static_cast<int8_t>(m[9]);
            out_metric->advance = m[10];
            if (out_glyph_index != nullptr) {
                *out_glyph_index = glyph_idx;
            }
            return true;
        }
    }
    return false;
}

ByteSpan FontFaceView::RawGlyphData(const GlyphMetric& metric) const {
    if (!valid() || info_.compression == FontCompression::ZlibChunk) {
        return {};
    }
    if (metric.data_size == 0) {
        return {pack_.data + info_.bitmap_offset, 0};
    }
    const uint64_t end =
        static_cast<uint64_t>(metric.data_offset) + static_cast<uint64_t>(metric.data_size);
    if (end > info_.bitmap_size) {
        return {};
    }
    return {pack_.data + info_.bitmap_offset + metric.data_offset, metric.data_size};
}

ByteSpan FontFaceView::CompressedChunk(uint32_t chunk_index) const {
    if (!valid() || info_.compression != FontCompression::ZlibChunk ||
        chunk_index >= info_.chunk_count) {
        return {};
    }
    const uint8_t* rec =
        pack_.data + info_.bitmap_offset + static_cast<std::size_t>(chunk_index) * kChunkEntrySize;
    const uint32_t offset = ReadLe32(rec);
    const uint32_t comp_size = ReadLe32(rec + 4);
    if (static_cast<uint64_t>(offset) + comp_size > info_.bitmap_size) {
        return {};
    }
    return {pack_.data + info_.bitmap_offset + offset, comp_size};
}

int FontFaceView::DecodeGlyph(const GlyphMetric& metric,
                              uint32_t glyph_index,
                              uint8_t* dst,
                              std::size_t dst_capacity,
                              ChunkDecompressFn decompress_fn,
                              void* decompress_ctx) const {
    if (!valid()) return -1;
    if (metric.width == 0 || metric.height == 0) return 0;

    const std::size_t expected = RowStride(metric.width, info_.bpp) * metric.height;
    if (expected > dst_capacity || dst == nullptr) return -1;

    if (info_.compression == FontCompression::Raw) {
        const ByteSpan raw = RawGlyphData(metric);
        if (raw.data == nullptr || raw.size != expected) return -1;
        std::memcpy(dst, raw.data, expected);
        return static_cast<int>(expected);
    }

    if (info_.compression == FontCompression::Rle) {
        const ByteSpan enc = RawGlyphData(metric);
        if (enc.data == nullptr || enc.size == 0) return -1;
        return DecodeGlyphRle(enc.data, enc.size, dst, expected);
    }

    if (info_.compression == FontCompression::ZlibChunk) {
        if (decompress_fn == nullptr || info_.chunk_glyphs == 0) return -1;
        const uint32_t chunk_index = glyph_index / info_.chunk_glyphs;
        const ByteSpan comp = CompressedChunk(chunk_index);
        if (comp.empty()) return -1;
        // Max uncompressed chunk size: chunk_glyphs * max single glyph bytes (up to 16 KiB)
        const std::size_t chunk_buf_cap =
            static_cast<std::size_t>(info_.chunk_glyphs) * GlyphLruCache::kMaxGlyphBitmapBytes;
        std::unique_ptr<uint8_t[]> scratch(new (std::nothrow) uint8_t[chunk_buf_cap]);
        if (!scratch) return -1;
        const std::size_t decompressed =
            decompress_fn(comp.data, comp.size, scratch.get(), chunk_buf_cap, decompress_ctx);
        if (decompressed == 0 ||
            static_cast<std::size_t>(metric.data_offset) + expected > decompressed) {
            return -1;
        }
        std::memcpy(dst, scratch.get() + metric.data_offset, expected);
        return static_cast<int>(expected);
    }

    return -1;
}

// ---------------------------------------------------------------------------
// FontPack
// ---------------------------------------------------------------------------

bool FontPack::Open(const uint8_t* data, std::size_t size, bool verify_crc32) {
    valid_ = false;
    pack_ = {};
    header_ = {};
    if (data == nullptr || size < kHeaderSize) {
        return false;
    }
    if (std::memcmp(data, kFontPackMagic, sizeof(kFontPackMagic)) != 0) {
        return false;
    }
    FontPackHeader hdr{};
    hdr.version = ReadLe16(data + 4);
    hdr.flags = ReadLe16(data + 6);
    hdr.total_size = ReadLe32(data + 8);
    hdr.face_count = ReadLe32(data + 12);
    hdr.crc32 = ReadLe32(data + 16);

    if (hdr.version != kFontPackVersion || hdr.total_size < kHeaderSize ||
        hdr.total_size > size || hdr.face_count == 0 || hdr.face_count > 64) {
        return false;
    }
    const uint64_t face_table_end =
        kHeaderSize + static_cast<uint64_t>(hdr.face_count) * kFaceEntrySize;
    if (face_table_end > hdr.total_size) {
        return false;
    }

    // Validate every face entry's offsets up front (zero heap allocations).
    for (uint32_t i = 0; i < hdr.face_count; ++i) {
        FontFaceInfo info{};
        const uint8_t* entry = data + kHeaderSize + static_cast<std::size_t>(i) * kFaceEntrySize;
        if (!ParseFaceEntry(entry, hdr.total_size, &info)) {
            return false;
        }
    }

    pack_ = {data, hdr.total_size};
    header_ = hdr;
    valid_ = true;

    if (verify_crc32 && !VerifyCrc32()) {
        valid_ = false;
        pack_ = {};
        return false;
    }
    return true;
}

bool FontPack::VerifyCrc32() const {
    if (!valid_ || pack_.size < kHeaderSize) return false;
    const uint32_t actual = ComputeCrc32(pack_.data + kHeaderSize, pack_.size - kHeaderSize);
    return actual == header_.crc32;
}

bool FontPack::GetFaceInfo(uint32_t index, FontFaceInfo* out_info) const {
    if (!valid_ || out_info == nullptr || index >= header_.face_count) {
        return false;
    }
    const uint8_t* entry = pack_.data + kHeaderSize + static_cast<std::size_t>(index) * kFaceEntrySize;
    return ParseFaceEntry(entry, header_.total_size, out_info);
}

FontFaceView FontPack::GetFace(uint32_t index) const {
    FontFaceInfo info{};
    if (!GetFaceInfo(index, &info)) {
        return {};
    }
    return FontFaceView(pack_, static_cast<uint8_t>(index), info);
}

FontFaceView FontPack::FindFace(uint8_t pixel_size, uint8_t bpp) const {
    if (!valid_) return {};
    for (uint32_t i = 0; i < header_.face_count; ++i) {
        FontFaceInfo info{};
        if (GetFaceInfo(i, &info) && info.pixel_size == pixel_size && info.bpp == bpp) {
            return FontFaceView(pack_, static_cast<uint8_t>(i), info);
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// GlyphLruCache
// ---------------------------------------------------------------------------

GlyphLruCache::GlyphLruCache(std::size_t byte_capacity) {
    // Budget per entry: kMaxGlyphBitmapBytes (pixels) + sizeof(Slot) + ~2 * sizeof(int32_t) (hash)
    const std::size_t per_entry_bytes = kMaxGlyphBitmapBytes + sizeof(Slot) + 2 * sizeof(int32_t);
    max_entries_ = std::max<std::size_t>(1, byte_capacity / per_entry_bytes);
    if (max_entries_ > std::numeric_limits<std::size_t>::max() / 2 ||
        max_entries_ > std::numeric_limits<std::size_t>::max() / kMaxGlyphBitmapBytes) {
        max_entries_ = 0;
        return;
    }
    const std::size_t hash_size = NextPow2(max_entries_ * 2);
    hash_mask_ = hash_size - 1;
    capacity_bytes_ = max_entries_ * (kMaxGlyphBitmapBytes + sizeof(Slot)) +
                      hash_size * sizeof(int32_t);

    slots_.reset(new (std::nothrow) Slot[max_entries_]);
    hash_table_.reset(new (std::nothrow) int32_t[hash_size]);
    pixel_pool_.reset(new (std::nothrow) uint8_t[max_entries_ * kMaxGlyphBitmapBytes]);
    if (!slots_ || !hash_table_ || !pixel_pool_) {
        slots_.reset();
        hash_table_.reset();
        pixel_pool_.reset();
        max_entries_ = 0;
        hash_mask_ = 0;
        capacity_bytes_ = 0;
        return;
    }
    Clear();
}

GlyphLruCache::~GlyphLruCache() = default;

void GlyphLruCache::Clear() {
    used_entries_ = 0;
    mru_head_ = -1;
    lru_tail_ = -1;
    hits_ = 0;
    misses_ = 0;
    evictions_ = 0;
    if (slots_) {
        for (std::size_t i = 0; i < max_entries_; ++i) {
            slots_[i] = Slot{};
        }
    }
    if (hash_table_) {
        const std::size_t hash_size = hash_mask_ + 1;
        for (std::size_t i = 0; i < hash_size; ++i) {
            hash_table_[i] = -1;
        }
    }
}

GlyphCacheStats GlyphLruCache::stats() const {
    return GlyphCacheStats{
        hits_,
        misses_,
        evictions_,
        used_entries_,
        max_entries_,
        capacity_bytes_,
    };
}

int32_t GlyphLruCache::FindSlot(uint64_t key) const {
    if (!valid()) return -1;
    std::size_t bucket = static_cast<std::size_t>(HashKey(key)) & hash_mask_;
    for (std::size_t probe = 0; probe <= hash_mask_; ++probe) {
        const int32_t idx = hash_table_[bucket];
        if (idx == -1) return -1;
        if (idx >= 0 && slots_[idx].occupied && slots_[idx].key == key) {
            return idx;
        }
        bucket = (bucket + 1) & hash_mask_;
    }
    return -1;
}

void GlyphLruCache::InsertHash(uint64_t key, int32_t slot_index) {
    std::size_t bucket = static_cast<std::size_t>(HashKey(key)) & hash_mask_;
    while (hash_table_[bucket] >= 0) {
        bucket = (bucket + 1) & hash_mask_;
    }
    hash_table_[bucket] = slot_index;
}

void GlyphLruCache::EraseHash(uint64_t key) {
    std::size_t bucket = static_cast<std::size_t>(HashKey(key)) & hash_mask_;
    while (hash_table_[bucket] != -1) {
        const int32_t idx = hash_table_[bucket];
        if (idx >= 0 && slots_[idx].key == key) {
            // Backward-shift deletion keeps open-addressing probe chains intact without tombstones.
            std::size_t hole = bucket;
            std::size_t next = (hole + 1) & hash_mask_;
            while (hash_table_[next] != -1) {
                const int32_t next_slot = hash_table_[next];
                const std::size_t ideal =
                    static_cast<std::size_t>(HashKey(slots_[next_slot].key)) & hash_mask_;
                const std::size_t dist_next = (next - ideal) & hash_mask_;
                const std::size_t dist_hole = (next - hole) & hash_mask_;
                if (dist_next >= dist_hole) {
                    hash_table_[hole] = next_slot;
                    hole = next;
                }
                next = (next + 1) & hash_mask_;
            }
            hash_table_[hole] = -1;
            return;
        }
        bucket = (bucket + 1) & hash_mask_;
    }
}

void GlyphLruCache::TouchMru(int32_t idx) {
    if (idx == mru_head_) return;
    Slot& s = slots_[idx];
    if (s.prev >= 0) slots_[s.prev].next = s.next;
    if (s.next >= 0) slots_[s.next].prev = s.prev;
    if (idx == lru_tail_) lru_tail_ = s.prev;

    s.prev = -1;
    s.next = mru_head_;
    if (mru_head_ >= 0) slots_[mru_head_].prev = idx;
    mru_head_ = idx;
    if (lru_tail_ < 0) lru_tail_ = idx;
}

int32_t GlyphLruCache::AllocateSlot() {
    if (used_entries_ < max_entries_) {
        const int32_t idx = static_cast<int32_t>(used_entries_++);
        slots_[idx].prev = -1;
        slots_[idx].next = -1;
        return idx;
    }
    // Evict LRU tail
    const int32_t victim = lru_tail_;
    EraseHash(slots_[victim].key);
    slots_[victim].occupied = false;
    ++evictions_;
    return victim;
}

const CachedGlyph* GlyphLruCache::Get(const FontFaceView& face, uint32_t codepoint) {
    if (!valid() || !face.valid()) return nullptr;
    const uint64_t key = MakeKey(face.face_index(), codepoint);
    const int32_t existing = FindSlot(key);
    if (existing >= 0) {
        ++hits_;
        TouchMru(existing);
        return &slots_[existing].glyph;
    }

    ++misses_;
    GlyphMetric metric{};
    uint32_t glyph_idx = 0;
    if (!face.LookupMetric(codepoint, &metric, &glyph_idx)) {
        return nullptr;
    }

    const int32_t slot_idx = AllocateSlot();
    uint8_t* dst = pixel_pool_.get() + static_cast<std::size_t>(slot_idx) * kMaxGlyphBitmapBytes;
    const int decoded = face.DecodeGlyph(
        metric, glyph_idx, dst, kMaxGlyphBitmapBytes, decompress_fn_, decompress_ctx_);
    if (decoded < 0) {
        // Undo fresh allocation if decode failed
        if (!slots_[slot_idx].occupied && static_cast<std::size_t>(slot_idx) == used_entries_ - 1) {
            --used_entries_;
        }
        return nullptr;
    }

    Slot& s = slots_[slot_idx];
    s.key = key;
    s.occupied = true;
    s.glyph.pixels = decoded > 0 ? dst : nullptr;
    s.glyph.pixel_bytes = static_cast<uint16_t>(decoded);
    s.glyph.width = metric.width;
    s.glyph.height = metric.height;
    s.glyph.x_offset = metric.x_offset;
    s.glyph.y_offset = metric.y_offset;
    s.glyph.advance = metric.advance;
    s.glyph.bpp = face.info().bpp;
    s.glyph.row_stride = static_cast<uint8_t>(RowStride(metric.width, face.info().bpp));

    InsertHash(key, slot_idx);
    TouchMru(slot_idx);
    return &s.glyph;
}

// ---------------------------------------------------------------------------
// 2bpp -> 1bpp thresholding & EPD framebuffer blitters
// ---------------------------------------------------------------------------

std::size_t Threshold2BppTo1Bpp(const CachedGlyph& src_2bpp,
                                uint8_t* dst_1bpp,
                                std::size_t dst_capacity,
                                uint8_t ink_threshold) {
    if (src_2bpp.bpp != 2 || src_2bpp.width == 0 || src_2bpp.height == 0 ||
        src_2bpp.pixels == nullptr || dst_1bpp == nullptr) {
        return 0;
    }
    const std::size_t dst_stride = RowStride(src_2bpp.width, 1);
    const std::size_t total_bytes = dst_stride * src_2bpp.height;
    if (total_bytes > dst_capacity) {
        return 0;
    }
    std::memset(dst_1bpp, 0, total_bytes);
    const std::size_t src_stride = src_2bpp.row_stride;
    for (uint8_t y = 0; y < src_2bpp.height; ++y) {
        const uint8_t* src_row = src_2bpp.pixels + static_cast<std::size_t>(y) * src_stride;
        uint8_t* dst_row = dst_1bpp + static_cast<std::size_t>(y) * dst_stride;
        for (uint8_t x = 0; x < src_2bpp.width; ++x) {
            const uint8_t ink = (src_row[x >> 2] >> (6 - (x & 3) * 2)) & 0x3u;
            if (ink >= ink_threshold) {
                dst_row[x >> 3] |= static_cast<uint8_t>(0x80u >> (x & 7));
            }
        }
    }
    return total_bytes;
}

void Blit2BppToFramebuffer(const CachedGlyph& glyph_2bpp,
                           int pen_x,
                           int pen_y,
                           uint8_t* fb_2bpp,
                           int fb_width,
                           int fb_height,
                           bool inverted) {
    if (glyph_2bpp.bpp != 2 || glyph_2bpp.width == 0 || glyph_2bpp.height == 0 ||
        glyph_2bpp.pixels == nullptr || fb_2bpp == nullptr || fb_width <= 0 || fb_height <= 0) {
        return;
    }
    const int dst_x0 = pen_x + glyph_2bpp.x_offset;
    const int dst_y0 = pen_y + glyph_2bpp.y_offset;
    const int fb_stride = fb_width / 4;  // 4 pixels per byte (2bpp, MSB-first)

    for (int gy = 0; gy < glyph_2bpp.height; ++gy) {
        const int dy = dst_y0 + gy;
        if (dy < 0 || dy >= fb_height) continue;
        const uint8_t* src_row =
            glyph_2bpp.pixels + static_cast<std::size_t>(gy) * glyph_2bpp.row_stride;
        uint8_t* dst_row = fb_2bpp + static_cast<std::size_t>(dy) * fb_stride;

        for (int gx = 0; gx < glyph_2bpp.width; ++gx) {
            const int dx = dst_x0 + gx;
            if (dx < 0 || dx >= fb_width) continue;
            const uint8_t ink = (src_row[gx >> 2] >> (6 - (gx & 3) * 2)) & 0x3u;
            if (ink == 0) continue;  // transparent background

            const unsigned shift = static_cast<unsigned>(6 - (dx & 3) * 2);
            uint8_t& byte = dst_row[dx >> 2];
            const uint8_t existing = (byte >> shift) & 0x3u;
            // DisplayService::Present2Bpp polarity: 0=black, 1=dark, 2=light, 3=white
            const uint8_t tone = inverted ? ink : static_cast<uint8_t>(3u - ink);
            const uint8_t blended = inverted ? std::max(existing, tone) : std::min(existing, tone);
            byte = static_cast<uint8_t>((byte & ~(0x3u << shift)) | (blended << shift));
        }
    }
}

void Blit2BppThresholdedTo1BppFramebuffer(const CachedGlyph& glyph_2bpp,
                                          int pen_x,
                                          int pen_y,
                                          uint8_t* fb_1bpp,
                                          int fb_width,
                                          int fb_height,
                                          uint8_t ink_threshold,
                                          bool inverted) {
    if (glyph_2bpp.bpp != 2 || glyph_2bpp.width == 0 || glyph_2bpp.height == 0 ||
        glyph_2bpp.pixels == nullptr || fb_1bpp == nullptr || fb_width <= 0 || fb_height <= 0) {
        return;
    }
    const int dst_x0 = pen_x + glyph_2bpp.x_offset;
    const int dst_y0 = pen_y + glyph_2bpp.y_offset;
    const int fb_stride = (fb_width + 7) / 8;

    for (int gy = 0; gy < glyph_2bpp.height; ++gy) {
        const int dy = dst_y0 + gy;
        if (dy < 0 || dy >= fb_height) continue;
        const uint8_t* src_row =
            glyph_2bpp.pixels + static_cast<std::size_t>(gy) * glyph_2bpp.row_stride;
        uint8_t* dst_row = fb_1bpp + static_cast<std::size_t>(dy) * fb_stride;

        for (int gx = 0; gx < glyph_2bpp.width; ++gx) {
            const int dx = dst_x0 + gx;
            if (dx < 0 || dx >= fb_width) continue;
            const uint8_t ink = (src_row[gx >> 2] >> (6 - (gx & 3) * 2)) & 0x3u;
            if (ink < ink_threshold) continue;
            const uint8_t mask = static_cast<uint8_t>(0x80u >> (dx & 7));
            // DisplayService::Present1Bpp polarity: 0=black, 1=white
            if (inverted) {
                dst_row[dx >> 3] |= mask;
            } else {
                dst_row[dx >> 3] &= static_cast<uint8_t>(~mask);
            }
        }
    }
}

void Blit1BppToFramebuffer(const CachedGlyph& glyph_1bpp,
                           int pen_x,
                           int pen_y,
                           uint8_t* fb_1bpp,
                           int fb_width,
                           int fb_height,
                           bool inverted) {
    if (glyph_1bpp.bpp != 1 || glyph_1bpp.width == 0 || glyph_1bpp.height == 0 ||
        glyph_1bpp.pixels == nullptr || fb_1bpp == nullptr || fb_width <= 0 || fb_height <= 0) {
        return;
    }
    const int dst_x0 = pen_x + glyph_1bpp.x_offset;
    const int dst_y0 = pen_y + glyph_1bpp.y_offset;
    const int fb_stride = (fb_width + 7) / 8;

    for (int gy = 0; gy < glyph_1bpp.height; ++gy) {
        const int dy = dst_y0 + gy;
        if (dy < 0 || dy >= fb_height) continue;
        const uint8_t* src_row =
            glyph_1bpp.pixels + static_cast<std::size_t>(gy) * glyph_1bpp.row_stride;
        uint8_t* dst_row = fb_1bpp + static_cast<std::size_t>(dy) * fb_stride;

        for (int gx = 0; gx < glyph_1bpp.width; ++gx) {
            const int dx = dst_x0 + gx;
            if (dx < 0 || dx >= fb_width) continue;
            if ((src_row[gx >> 3] & (0x80u >> (gx & 7))) == 0) continue;
            const uint8_t mask = static_cast<uint8_t>(0x80u >> (dx & 7));
            if (inverted) {
                dst_row[dx >> 3] |= mask;
            } else {
                dst_row[dx >> 3] &= static_cast<uint8_t>(~mask);
            }
        }
    }
}

}  // namespace note4::reader
