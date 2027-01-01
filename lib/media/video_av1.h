// AV1 decoder for key frames and intra-only frames (AVIF, still pictures) of all profiles, written from the
// AV1 Bitstream & Decoding Process Specification. Frames with inter prediction are refused.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "media/types.h"
#include "media/video_workers.h"
#include "media/video_av1_dsp.h"
#include "media/video_av1_header.h"
#include "media/video_av1_rgb.h"
#include "media/video_av1_tables.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace media {

namespace av1_detail {

// ============================================================================
// Symbol decoder (section 8.2)
// ============================================================================
class SymbolDecoder {
public:
    void init(const uint8_t* data, size_t size, bool adapt) {
        ptr_ = data;
        end_ = data + size;
        window_ = 0;
        range_ = 1u << 15;
        count_ = -15;
        adapt_ = adapt;
        refill();
    }

    // cdf holds 32768 minus the cumulative probabilities of n - 1 symbols, then the adaption counter
    template<int n> int symbol(uint16_t* cdf) { return symbol(cdf, n); }
    int symbol(uint16_t* cdf, int n) {
        const uint32_t value = static_cast<uint32_t>(window_ >> 48), r = range_ >> 8;
        uint32_t cur = range_, prev;
        int s = -1;
        do {
            ++s;
            prev = cur;
            cur = s < n - 1 ? ((r * (cdf[s] >> 6)) >> 1) + 4u * static_cast<uint32_t>(n - s - 1) : 0;
        } while (value < cur);
        renormalize(prev - cur, cur);
        if (adapt_) {
            const int count = cdf[n - 1], rate = 3 + (count > 15) + (count > 31) + std::min(floor_log2(static_cast<uint32_t>(n)), 2);
            for (int i = 0; i < s; ++i) cdf[i] = static_cast<uint16_t>(cdf[i] + ((32768 - cdf[i]) >> rate));
            for (int i = s; i < n - 1; ++i) cdf[i] = static_cast<uint16_t>(cdf[i] - (cdf[i] >> rate));
            cdf[n - 1] = static_cast<uint16_t>(count + (count < 32));
        }
        return s;
    }

    int boolean(uint16_t* cdf) { return symbol<2>(cdf); }
    // A flag with the inverse probability q that is not adapted
    int boolean_fixed(uint32_t q) {
        const uint32_t cur = (((range_ >> 8) * (q >> 6)) >> 1) + 4;
        const bool v = static_cast<uint32_t>(window_ >> 48) < cur;
        if (v) renormalize(cur, 0);
        else renormalize(range_ - cur, cur);
        return v;
    }
    int bit() { return boolean_fixed(16384); }
    int literal(int n) {
        int v = 0;
        while (n-- > 0) v = 2 * v + bit();
        return v;
    }
    // NS(n) of section 4.10.10
    int uniform(int n) {
        const int w = floor_log2(static_cast<uint32_t>(n)) + 1, m = (1 << w) - n, v = literal(w - 1);
        return v < m ? v : (v << 1) - m + bit();
    }

private:
    void renormalize(uint32_t range, uint32_t sub) {
        window_ -= static_cast<uint64_t>(sub) << 48;
        const int bits = 15 - floor_log2(range);
        range_ = range << bits;
        window_ <<= bits;
        count_ -= bits;
        if (count_ < 0) refill();
    }
    // The bits of the stream are inverted, behind its end follow zeros
    void refill() {
        while (count_ <= 40) {
            const uint8_t b = ptr_ < end_ ? *ptr_++ : uint8_t(0);
            window_ |= static_cast<uint64_t>(static_cast<uint8_t>(~b)) << (40 - count_);
            count_ += 8;
        }
    }

    const uint8_t *ptr_ = nullptr, *end_ = nullptr;
    uint64_t window_ = 0;
    uint32_t range_ = 0;
    int count_ = 0; // bits below the 16 bits that are compared
    bool adapt_ = false;
};

// ============================================================================
// CDFs that adapt within a tile
// ============================================================================
struct Cdfs {
    uint16_t intra_frame_y_mode[5][5][13], uv_mode[2][13][14], angle_delta[8][7], intrabc[2], partition[5][4][10];
    uint16_t tx_depth[4][3][3], txfm_split[21][2], filter_intra_mode[5], filter_intra[22][2], segment_id[3][8], skip[3][2];
    uint16_t palette_size[2][7][7], palette_color[2][7][5][8], palette_y_mode[7][3][2], palette_uv_mode[2][2];
    uint16_t delta_q[4], delta_lf[5][4]; // the last one without delta_lf_multi
    uint16_t intra_tx_type_set1[2][13][7], intra_tx_type_set2[3][13][5];
    uint16_t inter_tx_type_set1[2][16], inter_tx_type_set2[12], inter_tx_type_set3[4][2];
    uint16_t cfl_sign[8], cfl_alpha[6][16], use_wiener[2], use_sgrproj[2], restoration_type[3];
    uint16_t mv_joint[4], mv_class[2][11], mv_class0_bit[2][2], mv_bit[2][10][2], mv_sign[2][2]; // of intrabc
    uint16_t txb_skip[5][13][2], eob_pt[7][2][2][11], eob_extra[5][2][9][2], dc_sign[2][3][2];
    uint16_t coeff_base_eob[5][2][4][3], coeff_base[5][2][42][4], coeff_br[5][2][21][4];

    void init(int base_q) {
        const auto set = []<class T>(T& dst, const T& src) { std::memcpy(&dst, &src, sizeof(T)); };
        set(intra_frame_y_mode, tab::cdf_intra_frame_y_mode);
        set(uv_mode, tab::cdf_uv_mode);
        set(angle_delta, tab::cdf_angle_delta);
        set(intrabc, tab::cdf_intrabc);
        set(partition, tab::cdf_partition);
        set(tx_depth, tab::cdf_tx_depth);
        set(txfm_split, tab::cdf_txfm_split);
        set(filter_intra_mode, tab::cdf_filter_intra_mode);
        set(filter_intra, tab::cdf_filter_intra);
        set(segment_id, tab::cdf_segment_id);
        set(skip, tab::cdf_skip);
        set(palette_size[0], tab::cdf_palette_y_size);
        set(palette_size[1], tab::cdf_palette_uv_size);
        set(palette_color[0], tab::cdf_palette_color_y);
        set(palette_color[1], tab::cdf_palette_color_uv);
        set(palette_y_mode, tab::cdf_palette_y_mode);
        set(palette_uv_mode, tab::cdf_palette_uv_mode);
        set(delta_q, tab::cdf_delta_q);
        for (auto& c : delta_lf) set(c, tab::cdf_delta_lf);
        set(intra_tx_type_set1, tab::cdf_intra_tx_type_set1);
        set(intra_tx_type_set2, tab::cdf_intra_tx_type_set2);
        set(inter_tx_type_set1, tab::cdf_inter_tx_type_set1);
        set(inter_tx_type_set2, tab::cdf_inter_tx_type_set2);
        set(inter_tx_type_set3, tab::cdf_inter_tx_type_set3);
        set(cfl_sign, tab::cdf_cfl_sign);
        set(cfl_alpha, tab::cdf_cfl_alpha);
        set(use_wiener, tab::cdf_use_wiener);
        set(use_sgrproj, tab::cdf_use_sgrproj);
        set(restoration_type, tab::cdf_restoration_type);
        set(mv_joint, tab::cdf_mv_joint);
        set(mv_class, tab::cdf_mv_class);
        for (int c = 0; c < 2; ++c) {
            set(mv_class0_bit[c], tab::cdf_mv_class0_bit);
            set(mv_bit[c], tab::cdf_mv_bit);
            set(mv_sign[c], tab::cdf_mv_sign);
        }
        const int q = base_q <= 20 ? 0 : base_q <= 60 ? 1 : base_q <= 120 ? 2 : 3;
        set(txb_skip, tab::cdf_txb_skip[q]);
        set(eob_pt, tab::cdf_eob_pt[q]);
        set(eob_extra, tab::cdf_eob_extra[q]);
        set(dc_sign, tab::cdf_dc_sign[q]);
        set(coeff_base_eob, tab::cdf_coeff_base_eob[q]);
        set(coeff_base, tab::cdf_coeff_base[q]);
        set(coeff_br, tab::cdf_coeff_br[q]);
    }
};

// ============================================================================
// Pictures
// ============================================================================
struct Plane {
    static constexpr int kBorder = 16;
    std::vector<Px> data;
    ptrdiff_t stride = 0;
    int width = 0, height = 0; // allocated

    void allocate(int w, int h) {
        width = w;
        height = h;
        stride = w + 2 * kBorder;
        data.assign(static_cast<size_t>(stride) * static_cast<size_t>(h + 2 * kBorder), 0);
    }
    Px* at(int x, int y) { return data.data() + (y + kBorder) * stride + x + kBorder; }
    const Px* at(int x, int y) const { return data.data() + (y + kBorder) * stride + x + kBorder; }
};

struct Picture {
    int width = 0, height = 0, bit_depth = 8;
    bool mono = false, key_frame = false, showable = false;
    uint8_t ss_x = 0, ss_y = 0;
    ColorInfo color;
    FilmGrain grain;
    Plane planes[3];

    int plane_count() const { return mono ? 1 : 3; }
    int plane_width(int p) const { return p ? (width + ss_x) >> ss_x : width; }
    int plane_height(int p) const { return p ? (height + ss_y) >> ss_y : height; }
};

struct Mv {
    int16_t row = 0, col = 0;
    bool operator==(const Mv&) const = default;
};

enum RefFrame : int8_t { REF_NOT_DECODED = -1, INTRA_FRAME = 0 };

// Kept for each 4x4 samples of the frame
struct ModeInfo {
    uint8_t size = 0, y_mode = 0, uv_mode = 0, segment_id = 0;
    uint8_t tx_size = 0; // InterTxSizes
    bool skip = false, is_inter = false;
    int8_t ref = REF_NOT_DECODED;
    uint8_t palette_size[2] = {};
    int8_t delta_lf[4] = {};
    Mv mv;
};

struct RestorationUnit {
    RestorationType type = RESTORE_NONE;
    uint8_t set = 0;
    int8_t wiener[2][3] = {};
    int8_t xqd[2] = {};
};

// ============================================================================
// Decoder
// ============================================================================
class Decoder {
public:
    VideoWorkers& workers() { return workers_; }
    void reset() {
        have_seq_ = have_frame_ = false;
        last_shown_ = nullptr;
        for (Picture*& s : slots_) s = nullptr;
    }

    // Handles the OBUs of a packet, and calls sink for each shown picture, which stays valid until the next
    // call. Returns false for damaged data and for frames that are not supported.
    template<class Sink> bool decode(const uint8_t* data, size_t size, Sink&& sink) {
        size_t pos = 0;
        pictures_ = 0;
        last_shown_ = nullptr;
        while (pos < size) {
            const uint8_t head = data[pos++];
            const int type = (head >> 3) & 15;
            int temporal_id = 0, spatial_id = 0;
            if (head & 0x80) return false;
            if (head & 4) {
                if (pos >= size) return false;
                temporal_id = data[pos] >> 5;
                spatial_id = (data[pos] >> 3) & 3;
                ++pos;
            }
            size_t length = size - pos;
            if (head & 2) {
                uint64_t v = 0;
                if (!read_leb128(data, size, pos, v) || v > size - pos) return false;
                length = static_cast<size_t>(v);
            }
            const uint8_t* obu = data + pos;
            pos += length;
            if (type != OBU_SEQUENCE_HEADER && type != OBU_TEMPORAL_DELIMITER && (head & 4) && have_seq_) {
                const int idc = seq_.operating_points[0].idc;
                if (idc && !((idc >> temporal_id) & (idc >> (spatial_id + 8)) & 1)) continue;
            }
            const Picture* shown = nullptr;
            if (!decode_obu(type, obu, length, temporal_id, spatial_id, shown)) {
                have_frame_ = false;
                return false;
            }
            if (shown) {
                last_shown_ = shown;
                sink(*shown);
            }
        }
        return true;
    }

    const SequenceHeader& sequence() const { return seq_; }
    const FrameHeader& frame() const { return hdr_; }

    // Which tools the blocks of the last frame really used, for the tests
    struct Usage {
        uint32_t palette_y = 0, palette_uv = 0, intrabc = 0, cfl = 0, filter_intra = 0, directional = 0, smooth = 0,
                 paeth = 0, delta_q = 0, delta_lf = 0, lossless = 0, cdef = 0, wiener = 0, sgrproj = 0, segments = 0,
                 tx_sizes = 0, tx_types = 0, block_sizes = 0, qmatrix = 0, split_tx = 0;
        void merge(const Usage& u) {
            palette_y += u.palette_y;
            palette_uv += u.palette_uv;
            intrabc += u.intrabc;
            cfl += u.cfl;
            filter_intra += u.filter_intra;
            directional += u.directional;
            smooth += u.smooth;
            paeth += u.paeth;
            delta_q += u.delta_q;
            delta_lf += u.delta_lf;
            lossless += u.lossless;
            wiener += u.wiener;
            sgrproj += u.sgrproj;
            qmatrix += u.qmatrix;
            split_tx += u.split_tx;
            segments |= u.segments;
            tx_sizes |= u.tx_sizes;
            tx_types |= u.tx_types;
            block_sizes |= u.block_sizes;
        }
    };
    const Usage& usage() const { return use_; }

private:
    // A temporal unit fills at most the 8 reference slots and shows one picture of each of the 4 spatial layers.
    // Without a limit a few bytes for each large empty picture would keep the decoder busy for hours.
    static constexpr int kMaxPicturesPerPacket = 16;

    enum ObuType {
        OBU_SEQUENCE_HEADER = 1, OBU_TEMPORAL_DELIMITER, OBU_FRAME_HEADER, OBU_TILE_GROUP, OBU_METADATA, OBU_FRAME,
        OBU_REDUNDANT_FRAME_HEADER,
    };
    enum Partition {
        PARTITION_NONE, PARTITION_HORZ, PARTITION_VERT, PARTITION_SPLIT, PARTITION_HORZ_A, PARTITION_HORZ_B,
        PARTITION_VERT_A, PARTITION_VERT_B, PARTITION_HORZ_4, PARTITION_VERT_4,
    };
    enum TxClass { TX_CLASS_2D, TX_CLASS_HORIZ, TX_CLASS_VERT };

    static bool read_leb128(const uint8_t* data, size_t size, size_t& pos, uint64_t& v) {
        v = 0;
        for (int i = 0; i < 8; ++i) {
            if (pos >= size) return false;
            const uint8_t b = data[pos++];
            v |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
            if (!(b & 0x80)) return true;
        }
        return false;
    }

    bool decode_obu(int type, const uint8_t* data, size_t size, int temporal_id, int spatial_id, const Picture*& shown) {
        BitReader br(data, size);
        switch (type) {
        case OBU_SEQUENCE_HEADER:
            have_frame_ = false;
            have_seq_ = seq_.parse(br);
            return have_seq_;
        case OBU_TEMPORAL_DELIMITER:
            have_frame_ = false;
            return true;
        case OBU_FRAME_HEADER:
        case OBU_REDUNDANT_FRAME_HEADER:
        case OBU_FRAME: {
            if (!have_seq_) return false;
            if (have_frame_) return type != OBU_FRAME; // a copy of the header
            hdr_ = FrameHeader{};
            if (!hdr_.parse(br, seq_, temporal_id, spatial_id)) {
                // Frames that refer to this one cannot be shown either
                for (Picture*& s : slots_) s = nullptr;
                return false;
            }
            if (++pictures_ > kMaxPicturesPerPacket) return false;
            if (hdr_.show_existing) return type != OBU_FRAME && show_existing(shown);
            start_frame();
            have_frame_ = true;
            if (type != OBU_FRAME) return true;
            br.byte_align();
            const size_t used = br.byte_pos();
            return decode_tile_group(data + used, size - used, shown);
        }
        case OBU_TILE_GROUP:
            return have_frame_ && decode_tile_group(data, size, shown);
        default:
            return true;
        }
    }

    // ------------------------------------------------------------------------
    // Frames
    // ------------------------------------------------------------------------
    Picture* new_picture() {
        for (auto& p : pool_) {
            bool used = p.get() == last_shown_;
            for (const Picture* s : slots_) used = used || s == p.get();
            if (!used) return p.get();
        }
        pool_.push_back(std::make_unique<Picture>());
        return pool_.back().get();
    }

    bool show_existing(const Picture*& shown) {
        Picture* p = slots_[hdr_.existing_idx];
        if (!p || !p->showable) return false;
        if (p->key_frame) {
            p->showable = false;
            for (Picture*& s : slots_) s = p;
        }
        shown = output(*p);
        return true;
    }

    void start_frame() {
        cur_ = new_picture();
        Picture& p = *cur_;
        p.width = static_cast<int>(hdr_.upscaled_width);
        p.height = static_cast<int>(hdr_.height);
        p.bit_depth = seq_.bit_depth;
        p.mono = seq_.mono;
        p.ss_x = seq_.ss_x;
        p.ss_y = seq_.ss_y;
        p.color = seq_.color;
        p.key_frame = hdr_.type == KEY_FRAME;
        p.showable = hdr_.showable;
        p.grain = hdr_.grain;
        planes_ = seq_.planes();
        max_px_ = (1 << p.bit_depth) - 1;
        // Blocks can reach beyond the frame by nearly a superblock.
        const int w = (hdr_.mi_cols * 4 + 127) & ~127, h = (hdr_.mi_rows * 4 + 127) & ~127;
        mi_stride_ = w / 4;
        const size_t cells = size_t(mi_stride_) * size_t(h / 4);
        // Keep small clips and single-tile stills free of thread startup costs.
        if ((!hdr_.intra() || hdr_.tile_cols() * hdr_.tile_rows() > 1) && p.width * p.height >= 64000)
            workers_.start();
        // Prepare the picture and mode map before any tile can use them.
        workers_.run_jobs(3, [&](int, int task) {
            if (task == 0) p.planes[0].allocate(w, h);
            else if (task == 1) {
                for (int c = 1; c < 3; ++c) {
                    if (c < planes_) p.planes[c].allocate(w >> p.ss_x, h >> p.ss_y);
                    else p.planes[c] = Plane{};
                }
                for (int c = 0; c < 2; ++c) lf_tx_size_[c].assign(c && seq_.mono ? 0 : cells, TX_4X4);
            } else mi_.assign(cells, ModeInfo{});
        });
        cdef_cols_ = w / 64;
        cdef_idx_.assign(static_cast<size_t>(cdef_cols_) * static_cast<size_t>(h / 64), -1);
        for (int i = 0; i < 3; ++i) {
            above_level_[i].assign(static_cast<size_t>(mi_stride_), 0);
            above_dc_[i].assign(static_cast<size_t>(mi_stride_), 0);
            units_[i].clear();
            if (i < planes_ && hdr_.lr_type[i] != RESTORE_NONE) {
                unit_cols_[i] = restoration_units(i, p.plane_width(i));
                unit_rows_[i] = restoration_units(i, p.plane_height(i));
                units_[i].resize(static_cast<size_t>(unit_cols_[i]) * static_cast<size_t>(unit_rows_[i]));
            }
        }
        for (auto& c : above_palette_) c.assign(hdr_.screen_content ? static_cast<size_t>(mi_stride_) * 8 : 0, 0);
        if (hdr_.qmatrix) build_quantizer_matrices();
        next_tile_ = 0;
        use_ = Usage{};
    }

    int restoration_units(int plane, int size) const {
        return std::max((size + (1 << (hdr_.lr_size_log2[plane] - 1))) >> hdr_.lr_size_log2[plane], 1);
    }

    struct Tile { const uint8_t* data; size_t size; int index; };

    // Each concurrent tile owns its entropy decoder, block scratch and above
    // contexts. Only the frame owner allocates the maps and sample planes.
    // Workers access disjoint superblock rectangles until the filter barrier.
    void bind_tile(Decoder& frame) {
        frame_ = &frame;
        seq_ = frame.seq_;
        hdr_ = frame.hdr_;
        cur_ = frame.cur_;
        std::copy_n(frame.slots_, 8, slots_);
        mi_stride_ = frame.mi_stride_;
        cdef_cols_ = frame.cdef_cols_;
        max_px_ = frame.max_px_;
        planes_ = frame.planes_;
        for (int p = 0; p < 3; ++p) {
            unit_cols_[p] = frame.unit_cols_[p];
            unit_rows_[p] = frame.unit_rows_[p];
            above_level_[p].resize(mi_stride_);
            above_dc_[p].resize(mi_stride_);
        }
        if (hdr_.screen_content)
            for (auto& c : above_palette_) c.resize(size_t(mi_stride_) * 8);
        use_ = Usage{};
    }

    bool decode_one_tile(int t, Tile tile) {
        const int cols = hdr_.tile_cols();
        return decode_tile(tile.data, tile.size, t / cols, t % cols);
    }

    // Section 5.11.1
    bool decode_tile_group(const uint8_t* data, size_t size, const Picture*& shown) {
        const int cols = hdr_.tile_cols(), count = cols * hdr_.tile_rows();
        const unsigned bits = hdr_.tile_cols_log2 + hdr_.tile_rows_log2;
        int first = 0, last = count - 1;
        BitReader br(data, size);
        if (count > 1 && br.read(1)) {
            first = static_cast<int>(br.read(bits));
            last = static_cast<int>(br.read(bits));
        }
        if (br.overrun() || first != next_tile_ || last < first || last >= count) return false;
        br.byte_align();
        size_t pos = br.byte_pos();
        tiles_.resize(last - first + 1);
        for (int t = first; t <= last; ++t) {
            size_t tile_size = size - pos;
            if (t != last) {
                if (tile_size < hdr_.tile_size_bytes) return false;
                size_t v = 0;
                for (int i = 0; i < hdr_.tile_size_bytes; ++i) v |= static_cast<size_t>(data[pos + static_cast<size_t>(i)]) << (8 * i);
                pos += hdr_.tile_size_bytes;
                if (v >= size - pos) return false;
                tile_size = v + 1;
            }
            if (!tile_size) return false;
            tiles_[t - first] = {data + pos, tile_size, t};
            pos += tile_size;
        }
        if (first == last) {
            if (!decode_one_tile(first, tiles_[0])) return false;
        } else {
            // Larger payloads usually take longer. Start them first so the
            // busiest worker has less work left at the frame barrier.
            if (last - first + 1 > VideoWorkers::kMax)
                std::sort(tiles_.begin(), tiles_.end(), [](const Tile& a, const Tile& b) { return a.size > b.size; });
            bool failed[VideoWorkers::kMax] = {};
            workers_.run_jobs(last - first + 1, [&](int i, int j) {
                if (failed[i]) return;
                Decoder* tile = this;
                if (i) {
                    auto& local = tile_decoders_[i - 1];
                    if (!local) local = std::make_unique<Decoder>();
                    tile = local.get();
                    if (j == i) tile->bind_tile(*this);
                }
                const auto& job = tiles_[j];
                failed[i] = !tile->decode_one_tile(job.index, job);
            });
            for (bool error : failed) if (error) return false;
            for (int i = 0; i < std::min(VideoWorkers::kMax - 1, last - first); ++i)
                if (tile_decoders_[i]) use_.merge(tile_decoders_[i]->use_);
        }
        next_tile_ = last + 1;
        if (next_tile_ == count) finish_frame(shown);
        return true;
    }

    // Sections 7.4 and 7.20
    void finish_frame(const Picture*& shown) {
        have_frame_ = false;
        filter_frame();
        for (int i = 0; i < 8; ++i)
            if (hdr_.refresh_flags & (1 << i)) slots_[i] = cur_;
        if (hdr_.show) shown = output(*cur_);
    }

    const Picture* output(const Picture& p) {
        if (!p.grain.apply) return &p;
        grain_picture_ = p;
        Px* planes[3] = {};
        ptrdiff_t strides[3] = {};
        for (int i = 0; i < p.plane_count(); ++i) {
            planes[i] = grain_picture_.planes[i].at(0, 0);
            strides[i] = grain_picture_.planes[i].stride;
        }
        const auto g = std::make_unique<GrainSynthesis>(p.grain, p.bit_depth, p.mono, p.ss_x, p.ss_y);
        g->apply(planes, strides, p.width, p.height, p.color.matrix == 0);
        return &grain_picture_;
    }

    // ------------------------------------------------------------------------
    // Tiles and partitions
    // ------------------------------------------------------------------------
    ModeInfo& mode_info(int row, int col) { return frame_->mi_[static_cast<size_t>(row) * static_cast<size_t>(mi_stride_) + static_cast<size_t>(col)]; }
    bool is_inside(int row, int col) const { return col >= col_start_ && col < col_end_ && row >= row_start_ && row < row_end_; }

    bool decode_tile(const uint8_t* data, size_t size, int tile_row, int tile_col) {
        row_start_ = hdr_.tile_row_starts[static_cast<size_t>(tile_row)];
        row_end_ = hdr_.tile_row_starts[static_cast<size_t>(tile_row) + 1];
        col_start_ = hdr_.tile_col_starts[static_cast<size_t>(tile_col)];
        col_end_ = hdr_.tile_col_starts[static_cast<size_t>(tile_col) + 1];
        sd_.init(data, size, !hdr_.disable_cdf_update);
        cdf_.init(hdr_.base_q);
        qindex_ = hdr_.base_q;
        update_quantizers();
        for (int p = 0; p < planes_; ++p) {
            const int from = col_start_ >> (p ? seq_.ss_x : 0), to = ((col_end_ + 31) & ~31) >> (p ? seq_.ss_x : 0);
            std::fill(above_level_[p].begin() + from, above_level_[p].begin() + to, uint8_t(0));
            std::fill(above_dc_[p].begin() + from, above_dc_[p].begin() + to, uint8_t(0));
            static constexpr int8_t kTaps[3] = {3, -7, 15};
            for (auto& pass : lr_ref_[p].wiener) std::memcpy(pass, kTaps, sizeof(kTaps));
            lr_ref_[p].xqd[0] = -32;
            lr_ref_[p].xqd[1] = 31;
        }
        std::memset(delta_lf_, 0, sizeof(delta_lf_));
        const int sb_size = seq_.sb128 ? BLOCK_128X128 : BLOCK_64X64, step = seq_.sb128 ? 32 : 16;
        for (int r = row_start_; r < row_end_; r += step) {
            std::memset(left_level_, 0, sizeof(left_level_));
            std::memset(left_dc_, 0, sizeof(left_dc_));
            for (int c = col_start_; c < col_end_; c += step) {
                read_deltas_ = hdr_.delta_q;
                clear_decoded_flags(r, c, step);
                read_restoration(r, c, step);
                if (!decode_partition(r, c, sb_size)) return false;
            }
        }
        return true;
    }

    // Section 5.11.3
    void clear_decoded_flags(int r, int c, int step) {
        for (int p = 0; p < planes_; ++p) {
            const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
            const int w = (col_end_ - c) >> sx, h = (row_end_ - r) >> sy, size_y = step >> sy;
            std::memset(decoded_[p], 0, sizeof(decoded_[p]));
            for (int x = -1; x <= (step >> sx); ++x) decoded_[p][0][x + 1] = x < w;
            for (int y = 0; y <= size_y; ++y) decoded_[p][y + 1][0] = y < h;
            decoded_[p][size_y + 1][0] = 0;
        }
    }

    // Section 5.11.4
    bool decode_partition(int r, int c, int size) {
        if (r >= hdr_.mi_rows || c >= hdr_.mi_cols) return true;
        const int n = tab::block_w4[size], half = n >> 1, quarter = half >> 1, bsl = floor_log2(static_cast<uint32_t>(n));
        const bool rows = r + half < hdr_.mi_rows, cols = c + half < hdr_.mi_cols;
        int partition = PARTITION_SPLIT;
        if (size < BLOCK_8X8) {
            partition = PARTITION_NONE;
        } else if (rows || cols) {
            const bool above = is_inside(r - 1, c) && tab::block_w4[mode_info(r - 1, c).size] < n;
            const bool left = is_inside(r, c - 1) && tab::block_h4[mode_info(r, c - 1).size] < n;
            uint16_t* cdf = cdf_.partition[bsl - 1][left * 2 + above];
            if (rows && cols) {
                partition = sd_.symbol(cdf, bsl == 1 ? 4 : bsl == 5 ? 8 : 10);
            } else {
                const auto p = [&](int v) { return static_cast<uint32_t>((v ? cdf[v - 1] : 32768) - (v == 9 ? 0 : cdf[v])); };
                uint32_t sum;
                if (cols) {
                    sum = p(PARTITION_VERT) + p(PARTITION_SPLIT) + p(PARTITION_HORZ_A) + p(PARTITION_VERT_A) +
                          (bsl == 5 ? cdf[PARTITION_VERT_B - 1] : p(PARTITION_VERT_B) + p(PARTITION_VERT_4));
                } else {
                    sum = p(PARTITION_HORZ) + p(PARTITION_SPLIT) + p(PARTITION_HORZ_A) + p(PARTITION_HORZ_B) +
                          p(PARTITION_VERT_A) + (bsl == 5 ? 0 : p(PARTITION_HORZ_4));
                }
                if (!sd_.boolean_fixed(sum)) partition = cols ? PARTITION_HORZ : PARTITION_VERT;
            }
        }
        const int sub = tab::partition_subsize[partition][size], split = tab::partition_subsize[PARTITION_SPLIT][size];
        if (sub >= BLOCK_SIZES) return false;
        const auto block = [&](int dr, int dc, int s) { return decode_block(r + dr, c + dc, s); };
        switch (partition) {
        case PARTITION_NONE: return block(0, 0, sub);
        case PARTITION_HORZ: return block(0, 0, sub) && (!rows || block(half, 0, sub));
        case PARTITION_VERT: return block(0, 0, sub) && (!cols || block(0, half, sub));
        case PARTITION_SPLIT:
            return decode_partition(r, c, sub) && decode_partition(r, c + half, sub) && decode_partition(r + half, c, sub) &&
                   decode_partition(r + half, c + half, sub);
        case PARTITION_HORZ_A: return block(0, 0, split) && block(0, half, split) && block(half, 0, sub);
        case PARTITION_HORZ_B: return block(0, 0, sub) && block(half, 0, split) && block(half, half, split);
        case PARTITION_VERT_A: return block(0, 0, split) && block(half, 0, split) && block(0, half, sub);
        case PARTITION_VERT_B: return block(0, 0, sub) && block(0, half, split) && block(half, half, split);
        default:
            for (int i = 0; i < 4; ++i) {
                const int dr = partition == PARTITION_HORZ_4 ? i * quarter : 0, dc = quarter * i - dr;
                if (i == 3 && (r + dr >= hdr_.mi_rows || c + dc >= hdr_.mi_cols)) break;
                if (!block(dr, dc, sub)) return false;
            }
            return true;
        }
    }

    // ------------------------------------------------------------------------
    // Blocks
    // ------------------------------------------------------------------------
    struct Block {
        int row = 0, col = 0, size = 0, w4 = 0, h4 = 0;
        bool has_chroma = false, avail_u = false, avail_l = false, avail_u_uv = false, avail_l_uv = false;
        bool skip = false, is_inter = false, lossless = false, filter_intra = false, var_tx = false;
        int segment = 0, tx_size = 0;
        int y_mode = DC_PRED, uv_mode = DC_PRED, angle[2] = {}, filter_intra_mode = 0, cfl_alpha[2] = {};
        int palette_size[2] = {};
        Mv mv;
        int max_luma_w = 0, max_luma_h = 0;
    };

    // Section 5.11.5
    bool decode_block(int r, int c, int size) {
        Block b;
        b.row = r;
        b.col = c;
        b.size = size;
        b.w4 = tab::block_w4[size];
        b.h4 = tab::block_h4[size];
        const int sx = seq_.ss_x, sy = seq_.ss_y;
        if (!seq_.mono) {
            b.has_chroma = !(b.h4 == 1 && sy && !(r & 1)) && !(b.w4 == 1 && sx && !(c & 1));
            if (tab::subsampled_size[size][sx][sy] >= BLOCK_SIZES) return false;
        }
        b.avail_u = is_inside(r - 1, c);
        b.avail_l = is_inside(r, c - 1);
        if (b.has_chroma) {
            b.avail_u_uv = sy && b.h4 == 1 ? is_inside(r - 2, c) : b.avail_u;
            b.avail_l_uv = sx && b.w4 == 1 ? is_inside(r, c - 2) : b.avail_l;
        }
        use_.block_sizes |= 1u << size;

        if (!read_intra_frame_mode_info(b)) return false;
        for (int p = 0; p < 2; ++p)
            if (b.palette_size[p]) read_color_map(b, p);
        read_block_tx_size(b);
        if (b.skip) reset_block_context(b);
        store_mode_info(b);
        if (b.is_inter) predict_intrabc(b);
        return residual(b);
    }

    void store_mode_info(const Block& b) {
        ModeInfo m;
        m.size = static_cast<uint8_t>(b.size);
        m.y_mode = static_cast<uint8_t>(b.y_mode);
        m.segment_id = static_cast<uint8_t>(b.segment);
        m.tx_size = static_cast<uint8_t>(b.tx_size);
        m.skip = b.skip;
        m.is_inter = b.is_inter;
        m.ref = INTRA_FRAME;
        m.mv = b.mv;
        for (int p = 0; p < 2; ++p) m.palette_size[p] = static_cast<uint8_t>(b.palette_size[p]);
        std::memcpy(m.delta_lf, delta_lf_, sizeof(m.delta_lf));
        const int w = std::min(b.w4, hdr_.mi_cols - b.col), h = std::min(b.h4, hdr_.mi_rows - b.row);
        for (int y = 0; y < h; ++y) {
            ModeInfo* row = &mode_info(b.row + y, b.col);
            for (int x = 0; x < w; ++x) {
                m.uv_mode = b.has_chroma ? static_cast<uint8_t>(b.uv_mode) : row[x].uv_mode;
                if (b.var_tx) m.tx_size = row[x].tx_size;
                row[x] = m;
            }
        }
        if (!hdr_.screen_content) return;
        for (int p = 0; p < 2; ++p) {
            if (!b.palette_size[p]) continue;
            for (int x = 0; x < b.w4; ++x) std::memcpy(above_palette(p, b.col + x), palette_[p], sizeof(palette_[p]));
            for (int y = 0; y < b.h4; ++y) std::memcpy(left_palette_[p][(b.row + y) & 31], palette_[p], sizeof(palette_[p]));
        }
    }
    uint16_t* above_palette(int p, int col) { return above_palette_[p].data() + static_cast<size_t>(col) * 8; }

    void reset_block_context(const Block& b) {
        for (int p = 0; p < (b.has_chroma ? 3 : 1); ++p) {
            const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
            // Blocks of 4 samples own the chroma of the block before them too
            const int x = b.col >> sx, w = (b.w4 + sx) >> sx, y = (b.row & 31) >> sy, h = (b.h4 + sy) >> sy;
            std::memset(above_level_[p].data() + x, 0, static_cast<size_t>(w));
            std::memset(above_dc_[p].data() + x, 0, static_cast<size_t>(w));
            std::memset(left_level_[p] + y, 0, static_cast<size_t>(h));
            std::memset(left_dc_[p] + y, 0, static_cast<size_t>(h));
        }
    }

    // Section 5.11.7
    bool read_intra_frame_mode_info(Block& b) {
        if (hdr_.seg_id_pre_skip && !read_segment_id(b)) return false;
        if (hdr_.seg_id_pre_skip && hdr_.seg_active(b.segment, SEG_SKIP)) {
            b.skip = true;
        } else {
            const int ctx = (b.avail_u && mode_info(b.row - 1, b.col).skip) + (b.avail_l && mode_info(b.row, b.col - 1).skip);
            b.skip = sd_.boolean(cdf_.skip[ctx]);
        }
        if (!hdr_.seg_id_pre_skip && !read_segment_id(b)) return false;
        b.lossless = hdr_.lossless[b.segment];
        use_.lossless += b.lossless;
        read_cdef(b);
        read_delta_q_lf(b);
        read_deltas_ = false;

        if (hdr_.intrabc && sd_.boolean(cdf_.intrabc)) {
            b.is_inter = true;
            ++use_.intrabc;
            return read_intrabc_mv(b);
        }
        const int above = b.avail_u ? mode_info(b.row - 1, b.col).y_mode : int(DC_PRED);
        const int left = b.avail_l ? mode_info(b.row, b.col - 1).y_mode : int(DC_PRED);
        b.y_mode = sd_.symbol<13>(cdf_.intra_frame_y_mode[tab::intra_mode_context[above]][tab::intra_mode_context[left]]);
        const auto read_angle = [&](int mode) {
            return b.size >= BLOCK_8X8 && is_directional(mode) ? sd_.symbol<7>(cdf_.angle_delta[mode - V_PRED]) - 3 : 0;
        };
        b.angle[0] = read_angle(b.y_mode);
        if (b.has_chroma) {
            const bool cfl = b.lossless ? tab::subsampled_size[b.size][seq_.ss_x][seq_.ss_y] == BLOCK_4X4 : std::max(b.w4, b.h4) <= 8;
            b.uv_mode = sd_.symbol(cdf_.uv_mode[cfl][b.y_mode], 13 + cfl);
            if (b.uv_mode == UV_CFL_PRED) read_cfl_alphas(b);
            b.angle[1] = read_angle(b.uv_mode);
        }
        if (hdr_.screen_content && b.size >= BLOCK_8X8 && b.w4 <= 16 && b.h4 <= 16) read_palette(b);
        if (seq_.filter_intra && b.y_mode == DC_PRED && !b.palette_size[0] && b.w4 <= 8 && b.h4 <= 8) {
            b.filter_intra = sd_.boolean(cdf_.filter_intra[b.size]);
            if (b.filter_intra) b.filter_intra_mode = sd_.symbol<5>(cdf_.filter_intra_mode);
            use_.filter_intra += b.filter_intra;
        }
        use_.directional += is_directional(b.y_mode) && b.y_mode != V_PRED && b.y_mode != H_PRED;
        use_.smooth += b.y_mode >= SMOOTH_PRED && b.y_mode <= SMOOTH_H_PRED;
        use_.paeth += b.y_mode == PAETH_PRED;
        return true;
    }
    static bool is_directional(int mode) { return mode >= V_PRED && mode <= D67_PRED; }

    // Sections 5.11.8 and 5.11.9
    bool read_segment_id(Block& b) {
        if (!hdr_.seg_enabled) return true;
        const int up = b.avail_u ? mode_info(b.row - 1, b.col).segment_id : -1;
        const int left = b.avail_l ? mode_info(b.row, b.col - 1).segment_id : -1;
        const int corner = b.avail_u && b.avail_l ? mode_info(b.row - 1, b.col - 1).segment_id : -1;
        const int pred = up < 0 ? std::max(left, 0) : left < 0 ? up : corner == up ? up : left;
        if (b.skip) {
            b.segment = pred;
        } else {
            int ctx = 0;
            if (corner >= 0) ctx = corner == up && corner == left ? 2 : corner == up || corner == left || up == left;
            const int diff = sd_.symbol<8>(cdf_.segment_id[ctx]), max = hdr_.last_active_segment + 1;
            b.segment = neg_deinterleave(diff, pred, max);
            if (b.segment < 0 || b.segment >= max) return false;
        }
        use_.segments |= 1u << b.segment;
        return true;
    }
    static int neg_deinterleave(int diff, int ref, int max) {
        if (!ref) return diff;
        if (ref >= max - 1) return max - diff - 1;
        const int limit = 2 * ref < max ? 2 * ref : 2 * (max - ref - 1);
        if (diff <= limit) return diff & 1 ? ref + ((diff + 1) >> 1) : ref - (diff >> 1);
        return 2 * ref < max ? diff : max - (diff + 1);
    }

    // Section 5.11.56
    void read_cdef(const Block& b) {
        if (b.skip || hdr_.coded_lossless || !seq_.cdef || hdr_.intrabc) return;
        const int row = b.row >> 4, col = b.col >> 4;
        const auto at = [&](int r, int c) -> int8_t& {
            return frame_->cdef_idx_[static_cast<size_t>(r) * static_cast<size_t>(cdef_cols_) + static_cast<size_t>(c)];
        };
        if (at(row, col) != -1) return;
        const int8_t v = static_cast<int8_t>(sd_.literal(hdr_.cdef_bits));
        for (int y = 0; y < b.h4; y += 16)
            for (int x = 0; x < b.w4; x += 16) at(row + (y >> 4), col + (x >> 4)) = v;
    }

    // Sections 5.11.35 and 5.11.36
    void read_delta_q_lf(const Block& b) {
        if (!read_deltas_ || (b.size == (seq_.sb128 ? BLOCK_128X128 : BLOCK_64X64) && b.skip)) return;
        const auto read_delta = [&](uint16_t* cdf) {
            int v = sd_.symbol<4>(cdf);
            if (v == 3) {
                const int bits = sd_.literal(3) + 1;
                v = sd_.literal(bits) + (1 << bits) + 1;
            }
            return v && sd_.bit() ? -v : v;
        };
        if (const int d = read_delta(cdf_.delta_q)) {
            qindex_ = std::clamp(qindex_ + d * (1 << hdr_.delta_q_res), 1, 255);
            update_quantizers();
            ++use_.delta_q;
        }
        if (!hdr_.delta_lf) return;
        const int count = !hdr_.delta_lf_multi ? 1 : seq_.mono ? 2 : 4;
        for (int i = 0; i < count; ++i) {
            const int d = read_delta(cdf_.delta_lf[hdr_.delta_lf_multi ? i : 4]);
            delta_lf_[i] = static_cast<int8_t>(std::clamp(delta_lf_[i] + d * (1 << hdr_.delta_lf_res), -63, 63));
            use_.delta_lf += d != 0;
        }
    }

    void read_cfl_alphas(Block& b) {
        const int signs = sd_.symbol<8>(cdf_.cfl_sign) + 1, u = signs / 3, v = signs % 3; // 0 is zero, 1 negative
        if (u) b.cfl_alpha[0] = (1 + sd_.symbol<16>(cdf_.cfl_alpha[(u - 1) * 3 + v])) * (u == 1 ? -1 : 1);
        if (v) b.cfl_alpha[1] = (1 + sd_.symbol<16>(cdf_.cfl_alpha[(v - 1) * 3 + u])) * (v == 1 ? -1 : 1);
        ++use_.cfl;
    }

    // ------------------------------------------------------------------------
    // Palettes (section 5.11.46 and the following ones)
    // ------------------------------------------------------------------------
    int palette_cache(const Block& b, int p, uint16_t* cache) {
        const int na = b.row % 16 ? mode_info(b.row - 1, b.col).palette_size[p] : 0;
        const int nl = b.avail_l ? mode_info(b.row, b.col - 1).palette_size[p] : 0;
        const uint16_t *a = above_palette(p, b.col), *l = left_palette_[p][b.row & 31];
        int n = 0;
        for (int i = 0, j = 0; i < na || j < nl;) {
            const uint16_t v = j >= nl || (i < na && a[i] <= l[j]) ? a[i++] : l[j++];
            if (!n || v != cache[n - 1]) cache[n++] = v;
        }
        return n;
    }

    void read_palette(Block& b) {
        const int bd = seq_.bit_depth, size_ctx = floor_log2(static_cast<uint32_t>(b.w4)) + floor_log2(static_cast<uint32_t>(b.h4)) - 2;
        // Colors from the neighbours, then ascending ones with deltas of at least min_delta
        const auto read_colors = [&](int p, int min_delta) {
            uint16_t cache[16], *colors = palette_[p];
            const int n = b.palette_size[p], cached = palette_cache(b, p, cache);
            int idx = 0;
            for (int i = 0; i < cached && idx < n; ++i)
                if (sd_.bit()) colors[idx++] = cache[i];
            if (idx < n) {
                colors[idx++] = static_cast<uint16_t>(sd_.literal(bd));
                int bits = idx < n ? bd - 3 + sd_.literal(2) : 0;
                for (; idx < n; ++idx) {
                    const int v = std::min(colors[idx - 1] + sd_.literal(bits) + min_delta, (1 << bd) - 1);
                    colors[idx] = static_cast<uint16_t>(v);
                    const int range = (1 << bd) - v - min_delta;
                    bits = std::min(bits, range < 2 ? 0 : floor_log2(static_cast<uint32_t>(range - 1)) + 1);
                }
            }
            std::sort(colors, colors + n);
        };
        if (b.y_mode == DC_PRED) {
            const int ctx = (b.avail_u && mode_info(b.row - 1, b.col).palette_size[0]) + (b.avail_l && mode_info(b.row, b.col - 1).palette_size[0]);
            if (sd_.boolean(cdf_.palette_y_mode[size_ctx][ctx])) {
                b.palette_size[0] = sd_.symbol<7>(cdf_.palette_size[0][size_ctx]) + 2;
                read_colors(0, 1);
                ++use_.palette_y;
            }
        }
        if (!b.has_chroma || b.uv_mode != DC_PRED || !sd_.boolean(cdf_.palette_uv_mode[b.palette_size[0] > 0])) return;
        const int n = b.palette_size[1] = sd_.symbol<7>(cdf_.palette_size[1][size_ctx]) + 2;
        read_colors(1, 0);
        ++use_.palette_uv;
        uint16_t* v = palette_[2];
        if (sd_.bit()) { // delta_encode_palette_colors_v
            const int bits = bd - 4 + sd_.literal(2), mask = (1 << bd) - 1;
            v[0] = static_cast<uint16_t>(sd_.literal(bd));
            for (int i = 1; i < n; ++i) {
                int d = sd_.literal(bits);
                if (d && sd_.bit()) d = -d;
                v[i] = static_cast<uint16_t>((v[i - 1] + d) & mask);
            }
        } else {
            for (int i = 0; i < n; ++i) v[i] = static_cast<uint16_t>(sd_.literal(bd));
        }
    }

    // Sections 5.11.49 and 5.11.50, p is 1 for both chroma planes
    void read_color_map(const Block& b, int p) {
        const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0, n = b.palette_size[p];
        int w = (b.w4 * 4) >> sx, h = (b.h4 * 4) >> sy;
        int on_w = std::min(b.w4, hdr_.mi_cols - b.col) * 4 >> sx, on_h = std::min(b.h4, hdr_.mi_rows - b.row) * 4 >> sy;
        if (w < 4) { w += 2; on_w += 2; }
        if (h < 4) { h += 2; on_h += 2; }
        uint8_t* map = color_map_[p];
        map[0] = static_cast<uint8_t>(sd_.uniform(n));
        auto& cdfs = cdf_.palette_color[p][n - 2];
        for (int i = 1; i < on_h + on_w - 1; ++i) {
            for (int j = std::min(i, on_w - 1); j >= std::max(0, i - on_h + 1); --j) {
                uint8_t* m = map + (i - j) * 64 + j;
                // The colors of the neighbours come first, by score and then by index
                int order[3], score[3], count = 0;
                const auto add = [&](int color, int s) {
                    for (int k = 0; k < count; ++k) {
                        if (order[k] == color) {
                            score[k] += s;
                            return;
                        }
                    }
                    order[count] = color;
                    score[count++] = s;
                };
                if (j > 0) add(m[-1], 2);
                if (j > 0 && i > j) add(m[-65], 1);
                if (i > j) add(m[-64], 2);
                for (int k = 1; k < count; ++k) {
                    for (int t = k; t > 0 && (score[t] > score[t - 1] || (score[t] == score[t - 1] && order[t] < order[t - 1])); --t) {
                        std::swap(score[t], score[t - 1]);
                        std::swap(order[t], order[t - 1]);
                    }
                }
                static constexpr int kMultipliers[3] = {1, 2, 2};
                int hash = 0;
                for (int k = 0; k < count; ++k) hash += score[k] * kMultipliers[k];
                int idx = sd_.symbol(cdfs[tab::palette_color_context[hash]], n);
                if (idx < count) {
                    *m = static_cast<uint8_t>(order[idx]);
                    continue;
                }
                // The others follow in their order
                idx -= count;
                int color = 0;
                for (;; ++color) {
                    bool used = false;
                    for (int k = 0; k < count; ++k) used = used || order[k] == color;
                    if (!used && idx-- == 0) break;
                }
                *m = static_cast<uint8_t>(color);
            }
        }
        for (int i = 0; i < on_h; ++i) std::memset(map + i * 64 + on_w, map[i * 64 + on_w - 1], static_cast<size_t>(w - on_w));
        for (int i = on_h; i < h; ++i) std::memcpy(map + i * 64, map + (on_h - 1) * 64, static_cast<size_t>(w));
    }

    // ------------------------------------------------------------------------
    // Transform sizes (sections 5.11.15 to 5.11.17)
    // ------------------------------------------------------------------------
    int above_tx_log2w(const Block& b, int row, int col) {
        if (row == b.row) {
            if (!b.avail_u) return 6;
            const ModeInfo& m = mode_info(row - 1, col);
            if (m.skip && m.is_inter) return floor_log2(tab::block_w4[m.size]) + 2;
        }
        return tab::tx_w_log2[mode_info(row - 1, col).tx_size];
    }
    int left_tx_log2h(const Block& b, int row, int col) {
        if (col == b.col) {
            if (!b.avail_l) return 6;
            const ModeInfo& m = mode_info(row, col - 1);
            if (m.skip && m.is_inter) return floor_log2(tab::block_h4[m.size]) + 2;
        }
        return tab::tx_h_log2[mode_info(row, col - 1).tx_size];
    }

    void read_block_tx_size(Block& b) {
        b.tx_size = b.lossless ? int(TX_4X4) : tab::max_tx_size_rect[b.size];
        if (hdr_.tx_mode != TX_MODE_SELECT || b.size == BLOCK_4X4 || b.lossless || (b.skip && b.is_inter)) return;
        if (b.is_inter) {
            const int max = b.tx_size, w = 1 << (tab::tx_w_log2[max] - 2), h = 1 << (tab::tx_h_log2[max] - 2);
            b.var_tx = true;
            for (int r = 0; r < b.h4; r += h)
                for (int c = 0; c < b.w4; c += w) read_var_tx_size(b, b.row + r, b.col + c, max, 0);
            return;
        }
        const int max = b.tx_size, depth = tab::max_tx_depth[b.size];
        int above = 0, left = 0;
        if (b.avail_u) {
            const ModeInfo& m = mode_info(b.row - 1, b.col);
            above = (m.is_inter ? floor_log2(tab::block_w4[m.size]) + 2 : above_tx_log2w(b, b.row, b.col)) >= tab::tx_w_log2[max];
        }
        if (b.avail_l) {
            const ModeInfo& m = mode_info(b.row, b.col - 1);
            left = (m.is_inter ? floor_log2(tab::block_h4[m.size]) + 2 : left_tx_log2h(b, b.row, b.col)) >= tab::tx_h_log2[max];
        }
        const int cat = depth >= 4 ? 3 : depth == 3 ? 2 : depth == 2 ? 1 : 0;
        for (int n = sd_.symbol(cdf_.tx_depth[cat][above + left], cat ? 3 : 2); n > 0; --n) b.tx_size = tab::split_tx_size[b.tx_size];
        use_.split_tx += b.tx_size != max;
    }

    void read_var_tx_size(Block& b, int row, int col, int tx, int depth) {
        if (row >= hdr_.mi_rows || col >= hdr_.mi_cols) return;
        const int lw = tab::tx_w_log2[tx], lh = tab::tx_h_log2[tx], w = 1 << (lw - 2), h = 1 << (lh - 2);
        bool split = false;
        if (tx != TX_4X4 && depth < 2) {
            const int above = above_tx_log2w(b, row, col) < lw, left = left_tx_log2h(b, row, col) < lh;
            const int max = std::min(4, floor_log2(static_cast<uint32_t>(std::max(b.w4, b.h4)))); // the square size
            split = sd_.boolean(cdf_.txfm_split[(tab::tx_size_sqr_up[tx] != max) * 3 + (4 - max) * 6 + above + left]);
        }
        if (split) {
            const int sub = tab::split_tx_size[tx], sw = 1 << (tab::tx_w_log2[sub] - 2), sh = 1 << (tab::tx_h_log2[sub] - 2);
            for (int i = 0; i < h; i += sh)
                for (int j = 0; j < w; j += sw) read_var_tx_size(b, row + i, col + j, sub, depth + 1);
            return;
        }
        for (int i = 0; i < std::min(h, hdr_.mi_rows - row); ++i)
            for (int j = 0; j < std::min(w, hdr_.mi_cols - col); ++j) mode_info(row + i, col + j).tx_size = static_cast<uint8_t>(tx);
        b.tx_size = tx;
    }

    // ------------------------------------------------------------------------
    // Intra block copy (sections 5.11.26, 5.11.31 and 7.10.2)
    // ------------------------------------------------------------------------
    struct MvStack {
        static constexpr int kMax = 8;
        Mv mv[kMax];
        int weight[kMax] = {}, count = 0;

        void add(Mv v, int w) {
            const auto round = [](int c) { return static_cast<int16_t>(c > 0 ? ((c + 3) >> 3) * 8 : -(((3 - c) >> 3) * 8)); };
            v = {round(v.row), round(v.col)};
            for (int i = 0; i < count; ++i) {
                if (mv[i] == v) {
                    weight[i] += w;
                    return;
                }
            }
            if (count == kMax) return;
            mv[count] = v;
            weight[count++] = w;
        }
        void sort(int from, int to) {
            for (int i = from + 1; i < to; ++i) {
                for (int j = i; j > from && weight[j - 1] < weight[j]; --j) {
                    std::swap(weight[j - 1], weight[j]);
                    std::swap(mv[j - 1], mv[j]);
                }
            }
        }
    };

    void build_intrabc_stack(const Block& b, MvStack& s) {
        const auto point = [&](int row, int col, int weight) {
            if (!is_inside(row, col)) return;
            const ModeInfo& m = mode_info(row, col);
            if (m.ref == INTRA_FRAME && m.is_inter) s.add(m.mv, weight);
        };
        const auto scan = [&](bool rows, int delta) {
            const int size4 = rows ? b.w4 : b.h4, pos = rows ? b.col : b.row, across = rows ? b.row : b.col;
            const int end = std::min({size4, (rows ? hdr_.mi_cols : hdr_.mi_rows) - pos, 16});
            const bool far = delta < -1;
            if (far) delta += across & 1;
            for (int i = 0; i < end;) {
                const int along = pos + i + (far ? 1 - (pos & 1) : 0);
                const int row = rows ? across + delta : along, col = rows ? along : across + delta;
                if (!is_inside(row, col)) break;
                const int cand = mode_info(row, col).size;
                int len = std::min<int>(size4, rows ? tab::block_w4[cand] : tab::block_h4[cand]);
                if (far) len = std::max(2, len);
                if (size4 >= 16) len = std::max(4, len);
                point(row, col, len * 2);
                i += len;
            }
        };
        scan(true, -1);
        scan(false, -1);
        if (std::max(b.w4, b.h4) <= 16) point(b.row - 1, b.col + b.w4, 4);
        const int nearest = s.count;
        for (int i = 0; i < nearest; ++i) s.weight[i] += 640;
        point(b.row - 1, b.col - 1, 4);
        scan(true, -3);
        scan(false, -3);
        if (b.h4 > 1) scan(true, -5);
        if (b.w4 > 1) scan(false, -5);
        s.sort(0, nearest);
        s.sort(nearest, s.count);
        for (int i = 0; i < s.count; ++i) {
            const auto clamp = [](int v, int pos, int size4, int end) {
                const int border = 128 + size4 * 32;
                return static_cast<int16_t>(std::clamp(v, -pos * 32 - border, (end - size4 - pos) * 32 + border));
            };
            s.mv[i] = {clamp(s.mv[i].row, b.row, b.h4, hdr_.mi_rows), clamp(s.mv[i].col, b.col, b.w4, hdr_.mi_cols)};
        }
    }

    int read_mv_component(int c) {
        const bool sign = sd_.boolean(cdf_.mv_sign[c]);
        const int cls = sd_.symbol<11>(cdf_.mv_class[c]);
        int mag;
        if (!cls) {
            mag = ((sd_.boolean(cdf_.mv_class0_bit[c]) << 3) | 7) + 1;
        } else {
            int d = 0;
            for (int i = 0; i < cls; ++i) d |= sd_.boolean(cdf_.mv_bit[c][i]) << i;
            mag = (2 << (cls + 2)) + ((d << 3) | 7) + 1;
        }
        return sign ? -mag : mag;
    }

    bool read_intrabc_mv(Block& b) {
        MvStack s;
        build_intrabc_stack(b, s);
        Mv pred = s.mv[0];
        if (pred == Mv{}) pred = s.mv[1];
        const int sb4 = seq_.sb128 ? 32 : 16;
        if (pred == Mv{}) {
            if (b.row - sb4 < row_start_) pred.col = static_cast<int16_t>(-(sb4 * 4 + 256) * 8);
            else pred.row = static_cast<int16_t>(-sb4 * 32);
        }
        const int joint = sd_.symbol<4>(cdf_.mv_joint);
        const int row = pred.row + (joint >= 2 ? read_mv_component(0) : 0);
        const int col = pred.col + (joint & 1 ? read_mv_component(1) : 0);
        if (std::abs(row) >= 1 << 14 || std::abs(col) >= 1 << 14 || (row & 7) || (col & 7)) return false;
        b.mv = {static_cast<int16_t>(row), static_cast<int16_t>(col)};

        // is_mv_valid of section 6.10.25: the source is decoded, in the tile and far enough away
        int top = b.row * 4 + (row >> 3), left = b.col * 4 + (col >> 3);
        const int bottom = top + b.h4 * 4, right = left + b.w4 * 4;
        if (b.has_chroma && b.w4 == 1 && seq_.ss_x) left -= 4;
        if (b.has_chroma && b.h4 == 1 && seq_.ss_y) top -= 4;
        if (top < row_start_ * 4 || left < col_start_ * 4 || bottom > row_end_ * 4 || right > col_end_ * 4) return false;
        const int sb_row = b.row / sb4, sb64_col = b.col >> 4, src_row = (bottom - 1) / (sb4 * 4), src_col = (right - 1) >> 6;
        const int per_row = ((col_end_ - col_start_ - 1) >> 4) + 1;
        if (src_row * per_row + src_col >= sb_row * per_row + sb64_col - 4) return false;
        return src_row <= sb_row && src_col < sb64_col - 4 + (5 + seq_.sb128) * (sb_row - src_row);
    }

    // Section 7.11.3.4 for whole samples, and half ones of subsampled chroma
    void predict_intrabc(const Block& b) {
        for (int p = 0; p < (b.has_chroma ? 3 : 1); ++p) {
            const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
            const int size = tab::subsampled_size[b.size][sx][sy], w = tab::block_w4[size] * 4, h = tab::block_h4[size] * 4;
            const int x = (b.col >> sx) * 4, y = (b.row >> sy) * 4, dx = b.mv.col >> 3, dy = b.mv.row >> 3;
            const bool half_x = sx && (dx & 1), half_y = sy && (dy & 1);
            Plane& plane = cur_->planes[p];
            const Px* src = plane.at(x + (dx >> sx), y + (dy >> sy));
            Px* dst = plane.at(x, y);
            const ptrdiff_t stride = plane.stride, right = half_x, down = half_y ? stride : 0;
            for (int i = 0; i < h; ++i, src += stride, dst += stride) {
                if (!half_x && !half_y) std::memcpy(dst, src, static_cast<size_t>(w) * sizeof(Px));
                else for (int j = 0; j < w; ++j) dst[j] = static_cast<Px>((src[j] + src[j + right] + src[j + down] + src[j + right + down] + 2) >> 2);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Residual (sections 5.11.34 to 5.11.39)
    // ------------------------------------------------------------------------
    bool residual(Block& b) {
        const int chunks_x = std::max(1, b.w4 >> 4), chunks_y = std::max(1, b.h4 >> 4);
        const int chunk = chunks_x > 1 || chunks_y > 1 ? int(BLOCK_64X64) : b.size;
        for (int cy = 0; cy < chunks_y; ++cy) {
            for (int cx = 0; cx < chunks_x; ++cx) {
                for (int p = 0; p < (b.has_chroma ? 3 : 1); ++p) {
                    const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
                    const int size = tab::subsampled_size[chunk][sx][sy];
                    const int w = tab::block_w4[size], h = tab::block_h4[size];
                    if (b.is_inter && !b.lossless && !p) {
                        if (!transform_tree(b, (b.col + cx * 16) * 4, (b.row + cy * 16) * 4, w * 4, h * 4)) return false;
                        continue;
                    }
                    const int tx = b.lossless ? int(TX_4X4) : p ? uv_tx_size(b) : b.tx_size;
                    const int step_x = 1 << (tab::tx_w_log2[tx] - 2), step_y = 1 << (tab::tx_h_log2[tx] - 2);
                    for (int y = 0; y < h; y += step_y)
                        for (int x = 0; x < w; x += step_x)
                            if (!transform_block(b, p, tx, ((cx * 16) >> sx) + x, ((cy * 16) >> sy) + y)) return false;
                }
            }
        }
        return true;
    }

    int uv_tx_size(const Block& b) const {
        const int tx = tab::max_tx_size_rect[tab::subsampled_size[b.size][seq_.ss_x][seq_.ss_y]];
        const int w = tab::tx_w_log2[tx], h = tab::tx_h_log2[tx];
        if (w < 6 && h < 6) return tx;
        return w == 4 ? TX_16X32 : h == 4 ? TX_32X16 : TX_32X32;
    }

    bool transform_tree(Block& b, int x, int y, int w, int h) {
        if (x >= hdr_.mi_cols * 4 || y >= hdr_.mi_rows * 4) return true;
        const int tx = mode_info(y >> 2, x >> 2).tx_size;
        if (w <= 1 << tab::tx_w_log2[tx] && h <= 1 << tab::tx_h_log2[tx]) {
            int found = 0;
            while (1 << tab::tx_w_log2[found] != w || 1 << tab::tx_h_log2[found] != h) ++found;
            return transform_block(b, 0, found, (x >> 2) - b.col, (y >> 2) - b.row);
        }
        const int sw = w >= h ? w / 2 : w, sh = h >= w ? h / 2 : h;
        for (int i = 0; i < h; i += sh)
            for (int j = 0; j < w; j += sw)
                if (!transform_tree(b, x + j, y + i, sw, sh)) return false;
        return true;
    }

    // x4 and y4 are relative to the block, in units of 4 samples of the plane
    bool transform_block(Block& b, int p, int tx, int x4, int y4) {
        const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
        const int px4 = (b.col >> sx) + x4, py4 = (b.row >> sy) + y4;
        if (px4 >= hdr_.mi_cols >> sx || py4 >= hdr_.mi_rows >> sy) return true;
        const int w4 = 1 << (tab::tx_w_log2[tx] - 2), h4 = 1 << (tab::tx_h_log2[tx] - 2);
        const int mask = seq_.sb128 ? 31 : 15;
        const int sub_x = (px4 << sx & mask) >> sx, sub_y = (py4 << sy & mask) >> sy;
        Plane& plane = cur_->planes[p];
        Px* dst = plane.at(px4 * 4, py4 * 4);
        if (!b.is_inter) {
            if (b.palette_size[p > 0]) {
                const uint8_t* map = color_map_[p > 0] + y4 * 4 * 64 + x4 * 4;
                for (int i = 0; i < h4 * 4; ++i)
                    for (int j = 0; j < w4 * 4; ++j) dst[i * plane.stride + j] = palette_[p][map[i * 64 + j]];
            } else {
                const bool cfl = p && b.uv_mode == UV_CFL_PRED;
                predict_intra(b, p, px4 * 4, py4 * 4, (p ? b.avail_l_uv : b.avail_l) || x4 > 0, (p ? b.avail_u_uv : b.avail_u) || y4 > 0,
                              decoded_[p][sub_y][sub_x + w4 + 1], decoded_[p][sub_y + h4 + 1][sub_x],
                              p == 0 ? b.y_mode : cfl ? int(DC_PRED) : b.uv_mode, tab::tx_w_log2[tx], tab::tx_h_log2[tx]);
                if (cfl) predict_chroma_from_luma(b, p, px4 * 4, py4 * 4, tx);
            }
            if (!p) {
                b.max_luma_w = (px4 + w4) * 4;
                b.max_luma_h = (py4 + h4) * 4;
            }
        }
        if (!b.skip && !read_coefficients(b, p, tx, px4, py4, dst, plane.stride)) return false;
        for (int i = 0; i < h4; ++i) {
            std::memset(frame_->lf_tx_size_[p > 0].data() + static_cast<size_t>(py4 + i) * static_cast<size_t>(mi_stride_) + px4, tx, static_cast<size_t>(w4));
            std::memset(&decoded_[p][sub_y + i + 1][sub_x + 1], 1, static_cast<size_t>(w4));
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Intra prediction (section 7.11.2)
    // ------------------------------------------------------------------------
    void predict_intra(const Block& b, int p, int x, int y, bool have_left, bool have_above, bool above_right, bool below_left,
                       int mode, int log2w, int log2h) {
        const int w = 1 << log2w, h = 1 << log2h, bd = seq_.bit_depth, max = max_px_;
        const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
        const int end_x = (col_end_ * 4) >> sx, end_y = (row_end_ * 4) >> sy;
        const ptrdiff_t stride = cur_->planes[p].stride;
        Px* dst = cur_->planes[p].at(x, y);

        const bool filter = !p && b.filter_intra, directional = !filter && is_directional(mode);
        const int angle = directional ? tab::mode_to_angle[mode] + b.angle[p > 0] * 3 : 0;
        // Vectors read up to 18 samples more than there are
        static constexpr int kPad = 20;
        alignas(16) Px above_buf[16 + 128 + kPad], left_buf[16 + 128 + kPad];
        Px *above = above_buf + 16, *left = left_buf + 16;
        const int need_above = directional && angle < 90 ? w + h : w, need_left = directional && angle > 180 ? w + h : h;
        if (have_above) {
            const int n = std::min({need_above, end_x - x, above_right ? 2 * w : w});
            std::memcpy(above, dst - stride, static_cast<size_t>(n) * sizeof(Px));
            std::fill(above + n, above + need_above, above[n - 1]);
        } else {
            std::fill(above, above + need_above, have_left ? dst[-1] : static_cast<Px>((1 << (bd - 1)) - 1));
        }
        if (have_left) {
            const int n = std::min({need_left, end_y - y, below_left ? 2 * h : h});
            for (int i = 0; i < n; ++i) left[i] = dst[i * stride - 1];
            std::fill(left + n, left + need_left, left[n - 1]);
        } else {
            std::fill(left, left + need_left, have_above ? dst[-stride] : static_cast<Px>((1 << (bd - 1)) + 1));
        }
        above[-1] = left[-1] = have_above ? dst[have_left ? -stride - 1 : -stride] : have_left ? dst[-1] : static_cast<Px>(1 << (bd - 1));

        if (filter) return predict_filter_intra(dst, stride, w, h, above, left, b.filter_intra_mode, max);
        if (mode == DC_PRED) return predict_dc(dst, stride, log2w, log2h, above, left, have_above, have_left, bd);
        if (mode == PAETH_PRED) {
            std::fill(above + w, above + w + 8, Px(0));
            return predict_paeth(dst, stride, w, h, above, left);
        }
        if (!directional) {
            std::fill(above + w, above + w + 8, Px(0));
            return predict_smooth(dst, stride, mode, log2w, log2h, above, left);
        }
        if (angle == 90) {
            for (int i = 0; i < h; ++i) std::memcpy(dst + i * stride, above, static_cast<size_t>(w) * sizeof(Px));
            return;
        }
        if (angle == 180) {
            for (int i = 0; i < h; ++i) std::fill(dst + i * stride, dst + i * stride + w, left[i]);
            return;
        }

        // Section 7.11.2.4
        bool up_above = false, up_left = false;
        if (seq_.intra_edge_filter) {
            if (angle > 90 && angle < 180 && w + h >= 24)
                above[-1] = left[-1] = static_cast<Px>((left[0] * 5 + above[-1] * 6 + above[0] * 5 + 8) >> 4);
            const bool smooth = neighbours_smooth(b, p);
            if (have_above && angle < 180)
                filter_edge(above, std::min(w, end_x - x) + (angle < 90 ? h : 0) + 1, edge_filter_strength(w + h, smooth, angle - 90));
            if (have_left && angle > 90)
                filter_edge(left, std::min(h, end_y - y) + (angle > 180 ? w : 0) + 1, edge_filter_strength(w + h, smooth, angle - 180));
            up_above = angle < 180 && edge_upsample(w + h, smooth, angle - 90);
            up_left = angle > 90 && edge_upsample(w + h, smooth, angle - 180);
            if (up_above) upsample_edge(above, need_above, max);
            if (up_left) upsample_edge(left, need_left, max);
        }
        const auto extend = [&](Px* edge, int n, bool up) {
            const int last = (n - 1) << up;
            std::fill(edge + last + 1, edge + last + 1 + 18, edge[last]);
        };
        if (angle < 90) {
            extend(above, need_above, up_above);
            return predict_zone1(dst, stride, w, h, above, up_above, tab::dr_intra_derivative[angle]);
        }
        if (angle > 180) {
            extend(left, need_left, up_left);
            alignas(16) Px turned[64 * 64];
            predict_zone1(turned, h, h, w, left, up_left, tab::dr_intra_derivative[270 - angle]);
            return transpose_block(dst, stride, turned, h, w, h);
        }
        extend(above, need_above, up_above);
        predict_zone2(dst, stride, w, h, above, left, up_above, up_left, tab::dr_intra_derivative[180 - angle], tab::dr_intra_derivative[angle - 90]);
    }

    // Section 7.11.2.8
    bool neighbours_smooth(const Block& b, int p) {
        const auto smooth = [&](int row, int col) {
            const ModeInfo& m = mode_info(row, col);
            const int mode = p ? m.uv_mode : m.y_mode;
            return m.ref <= INTRA_FRAME && mode >= SMOOTH_PRED && mode <= SMOOTH_H_PRED;
        };
        if (!p) return (b.avail_u && smooth(b.row - 1, b.col)) || (b.avail_l && smooth(b.row, b.col - 1));
        const int sx = seq_.ss_x, sy = seq_.ss_y;
        return (b.avail_u_uv && smooth(b.row - 1 - (sy && (b.row & 1)), b.col + (sx && !(b.col & 1)))) ||
               (b.avail_l_uv && smooth(b.row + (sy && !(b.row & 1)), b.col - 1 - (sx && (b.col & 1))));
    }

    // Section 7.11.5. Blocks with this mode have one transform in each chroma plane.
    void predict_chroma_from_luma(const Block& b, int p, int x, int y, int tx) {
        const int log2w = tab::tx_w_log2[tx], log2h = tab::tx_h_log2[tx], w = 1 << log2w, h = 1 << log2h;
        if (p == 1) {
            const int sx = seq_.ss_x, sy = seq_.ss_y, shift = 3 - sx - sy;
            const Plane& luma = cur_->planes[0];
            const int on_w = std::clamp((b.max_luma_w >> sx) - x, 1, w), on_h = std::clamp((b.max_luma_h >> sy) - y, 1, h);
            int sum = 0;
            for (int i = 0; i < h; ++i) {
                int16_t* out = cfl_luma_ + i * 32;
                if (i >= on_h) {
                    std::memcpy(out, out - 32, static_cast<size_t>(w) * sizeof(int16_t));
                } else {
                    const Px *s = luma.at(x << sx, (y + i) << sy), *t = s + (sy ? luma.stride : 0);
                    if (!sx) for (int j = 0; j < on_w; ++j) out[j] = static_cast<int16_t>((s[j] + (sy ? t[j] : 0)) << shift);
                    else if (!sy) for (int j = 0; j < on_w; ++j) out[j] = static_cast<int16_t>((s[2 * j] + s[2 * j + 1]) << shift);
                    else for (int j = 0; j < on_w; ++j) out[j] = static_cast<int16_t>((s[2 * j] + s[2 * j + 1] + t[2 * j] + t[2 * j + 1]) << shift);
                    std::fill(out + on_w, out + w, out[on_w - 1]);
                }
                for (int j = 0; j < w; ++j) sum += out[j];
            }
            cfl_average_ = round2(sum, log2w + log2h);
        }
        Plane& plane = cur_->planes[p];
        predict_cfl(plane.at(x, y), plane.stride, w, h, cfl_luma_, cfl_average_, b.cfl_alpha[p - 1], max_px_);
    }

    // ------------------------------------------------------------------------
    // Coefficients (section 5.11.39) and dequantization (section 7.12.3)
    // ------------------------------------------------------------------------
    void update_quantizers() {
        const int bd = (seq_.bit_depth - 8) / 2;
        for (int s = 0; s < 8; ++s) {
            const int q = hdr_.segment_qindex(s, qindex_);
            for (int p = 0; p < 3; ++p) {
                quant_[s][p][0] = tab::dc_qlookup[bd][std::clamp(q + hdr_.delta_q_dc[p], 0, 255)];
                quant_[s][p][1] = tab::ac_qlookup[bd][std::clamp(q + hdr_.delta_q_ac[p], 0, 255)];
            }
        }
    }

    // The smaller matrices are samples of the ones for 32x32 and 32x16
    void build_quantizer_matrices() {
        for (int p = 0; p < planes_; ++p) {
            if (hdr_.qm_level[p] >= 15) continue;
            const uint8_t* table = tab::quantizer_matrix[hdr_.qm_level[p]][p > 0];
            for (int tx = 0; tx < TX_SIZES_ALL; ++tx) {
                const int w = std::min(32, 1 << tab::tx_w_log2[tx]), h = std::min(32, 1 << tab::tx_h_log2[tx]);
                const int fw = w < h ? 16 : 32, fh = w > h ? 16 : 32, rw = fw / w, rh = fh / h;
                auto& m = qmatrix_[p][tx];
                m.resize(static_cast<size_t>(w * h));
                for (int i = 0; i < h; ++i) {
                    for (int j = 0; j < w; ++j) {
                        const int r = rh * i + (rh + 1) / 2 - 1, c = rw * j + (rw + 1) / 2 - 1;
                        const int lo = std::min(r, c), hi = std::max(r, c);
                        m[static_cast<size_t>(i * w + j)] = w == h ? table[hi * (hi + 1) / 2 + lo] : table[528 + (w > h ? r * 32 + c : c * 32 + r)];
                    }
                }
            }
        }
    }

    static const uint16_t* default_scan(int tx) {
        static constexpr const uint16_t* kScan[TX_SIZES_ALL] = {
            tab::scan_4x4,   tab::scan_8x8,   tab::scan_16x16, tab::scan_32x32, tab::scan_32x32, tab::scan_4x8,   tab::scan_8x4,
            tab::scan_8x16,  tab::scan_16x8,  tab::scan_16x32, tab::scan_32x16, tab::scan_32x32, tab::scan_32x32, tab::scan_4x16,
            tab::scan_16x4,  tab::scan_8x32,  tab::scan_32x8,  tab::scan_16x32, tab::scan_32x16,
        };
        return kScan[tx];
    }

    // Returns the set of section 5.11.48: 0 is only DCT, 1 to 3 the ones for intra or inter blocks
    int tx_set(const Block& b, int tx) const {
        const int sqr = tab::tx_size_sqr[tx], up = tab::tx_size_sqr_up[tx];
        if (up > TX_32X32) return 0;
        if (b.is_inter) return hdr_.reduced_tx_set || up == TX_32X32 ? 3 : sqr == TX_16X16 ? 2 : 1;
        if (up == TX_32X32) return 0;
        return hdr_.reduced_tx_set || sqr == TX_16X16 ? 2 : 1;
    }

    int read_tx_type(const Block& b, int tx) {
        const int set = tx_set(b, tx), sqr = tab::tx_size_sqr[tx];
        if (!set || hdr_.segment_qindex(b.segment, hdr_.base_q) == 0) return DCT_DCT;
        if (b.is_inter) {
            if (set == 1) return tab::tx_type_inter_inv_set1[sd_.symbol<16>(cdf_.inter_tx_type_set1[sqr])];
            if (set == 2) return tab::tx_type_inter_inv_set2[sd_.symbol<12>(cdf_.inter_tx_type_set2)];
            return tab::tx_type_inter_inv_set3[sd_.boolean(cdf_.inter_tx_type_set3[sqr])];
        }
        const int dir = b.filter_intra ? tab::filter_intra_mode_to_dir[b.filter_intra_mode] : b.y_mode;
        if (set == 1) return tab::tx_type_intra_inv_set1[sd_.symbol<7>(cdf_.intra_tx_type_set1[sqr][dir])];
        return tab::tx_type_intra_inv_set2[sd_.symbol<5>(cdf_.intra_tx_type_set2[sqr][dir])];
    }

    int uv_tx_type(const Block& b, int tx, int px4, int py4) const {
        const int set = tx_set(b, tx);
        int type = tab::mode_to_txfm[b.uv_mode];
        if (b.is_inter) type = tx_types_[std::max(0, (py4 << seq_.ss_y) - b.row)][std::max(0, (px4 << seq_.ss_x) - b.col)];
        const bool in_set = b.is_inter ? tab::tx_type_in_set_inter[set][type] : tab::tx_type_in_set_intra[set][type];
        return in_set ? type : int(DCT_DCT);
    }

    bool read_coefficients(const Block& b, int p, int tx, int px4, int py4, Px* dst, ptrdiff_t stride) {
        const int w4 = 1 << (tab::tx_w_log2[tx] - 2), h4 = 1 << (tab::tx_h_log2[tx] - 2), ptype = p > 0;
        const int size_ctx = (tab::tx_size_sqr[tx] + tab::tx_size_sqr_up[tx] + 1) >> 1;
        const int left4 = ((py4 << (p ? seq_.ss_y : 0)) & 31) >> (p ? seq_.ss_y : 0);
        uint8_t *al = above_level_[p].data() + px4, *ad = above_dc_[p].data() + px4, *ll = left_level_[p] + left4, *ld = left_dc_[p] + left4;

        int ctx = 0;
        if (!p) {
            if (w4 != b.w4 || h4 != b.h4) {
                int top = 0, left = 0;
                for (int i = 0; i < w4; ++i) top = std::max<int>(top, al[i]);
                for (int i = 0; i < h4; ++i) left = std::max<int>(left, ll[i]);
                const int hi = std::max(top, left), lo = std::min(top, left);
                ctx = !hi ? 1 : !lo ? 2 + (hi > 3) : hi <= 3 ? 4 : lo <= 3 ? 5 : 6;
            }
        } else {
            int above = 0, left = 0;
            for (int i = 0; i < w4; ++i) above |= al[i] | ad[i];
            for (int i = 0; i < h4; ++i) left |= ll[i] | ld[i];
            const int size = tab::subsampled_size[b.size][seq_.ss_x][seq_.ss_y];
            ctx = 7 + (above != 0) + (left != 0) + (tab::block_w4[size] * tab::block_h4[size] > w4 * h4 ? 3 : 0);
        }
        int level_sum = 0, dc_category = 0;
        const bool all_zero = sd_.boolean(cdf_.txb_skip[size_ctx][ctx]);
        int type = DCT_DCT;
        if (!p) {
            if (!all_zero) type = read_tx_type(b, tx);
            if (b.is_inter)
                for (int i = 0; i < h4; ++i) std::memset(&tx_types_[py4 - b.row + i][px4 - b.col], type, static_cast<size_t>(w4));
        } else if (!all_zero) {
            type = uv_tx_type(b, tx, px4, py4);
        }
        if (!all_zero) {
            if (b.lossless) type = DCT_DCT;
            use_.tx_sizes |= 1u << tx;
            use_.tx_types |= 1u << type;
            int dc_sum = 0;
            for (int i = 0; i < w4; ++i) dc_sum += ad[i] == 2 ? 1 : -int(ad[i]);
            for (int i = 0; i < h4; ++i) dc_sum += ld[i] == 2 ? 1 : -int(ld[i]);
            const int dc_ctx = dc_sum < 0 ? 1 : dc_sum > 0 ? 2 : 0;
            const int cls = type == V_DCT || type == V_ADST || type == V_FLIPADST   ? TX_CLASS_VERT
                            : type == H_DCT || type == H_ADST || type == H_FLIPADST ? TX_CLASS_HORIZ
                                                                                     : TX_CLASS_2D;
            const Residue r{dst, stride, tx, type, size_ctx, ptype, dc_ctx, p, b.segment, b.lossless};
            const bool ok = cls == TX_CLASS_2D ? read_levels<TX_CLASS_2D>(r, level_sum, dc_category)
                            : cls == TX_CLASS_VERT ? read_levels<TX_CLASS_VERT>(r, level_sum, dc_category)
                                                   : read_levels<TX_CLASS_HORIZ>(r, level_sum, dc_category);
            if (!ok) return false;
        }
        // Behind the edges of the frame the contexts count as 0
        const int on_w = std::min(w4, (hdr_.mi_cols >> (p ? seq_.ss_x : 0)) - px4), on_h = std::min(h4, (hdr_.mi_rows >> (p ? seq_.ss_y : 0)) - py4);
        for (int i = 0; i < w4; ++i) {
            al[i] = static_cast<uint8_t>(i < on_w ? level_sum : 0);
            ad[i] = static_cast<uint8_t>(i < on_w ? dc_category : 0);
        }
        for (int i = 0; i < h4; ++i) {
            ll[i] = static_cast<uint8_t>(i < on_h ? level_sum : 0);
            ld[i] = static_cast<uint8_t>(i < on_h ? dc_category : 0);
        }
        return true;
    }

    struct Residue {
        Px* dst;
        ptrdiff_t stride;
        int tx, type, size_ctx, ptype, dc_ctx, plane, segment;
        bool lossless;
    };

    // Reads the levels and signs of a transform block, and adds its residual to the prediction
    template<int cls> bool read_levels(const Residue& r, int& level_sum, int& dc_category) {
        const int adjusted = tab::adjusted_tx_size[r.tx], bwl = tab::tx_w_log2[adjusted], bhl = tab::tx_h_log2[adjusted];
        const int width = 1 << bwl, height = 1 << bhl;

        // End of the block
        const int eob_size = bwl + bhl - 4, eob_ctx = eob_size >= 5 ? 0 : cls != TX_CLASS_2D;
        const int eob_pt = sd_.symbol(cdf_.eob_pt[eob_size][r.ptype][eob_ctx], 5 + eob_size) + 1;
        int eob = eob_pt < 2 ? eob_pt : (1 << (eob_pt - 2)) + 1;
        if (eob_pt >= 3) {
            int shift = eob_pt - 3;
            if (sd_.boolean(cdf_.eob_extra[r.size_ctx][r.ptype][eob_pt - 3])) eob += 1 << shift;
            while (shift-- > 0)
                if (sd_.bit()) eob += 1 << shift;
        }

        // Levels up to 15, with 4 zeros behind each row and 4 rows of them
        const int stride = width + 4;
        alignas(16) uint8_t levels[(32 + 4) * (32 + 4)];
        std::memset(levels, 0, static_cast<size_t>(stride * (height + 4)));
        const uint16_t* scan = default_scan(r.tx);
        const auto position = [&](int c) __attribute__((always_inline)) {
            if constexpr (cls == TX_CLASS_2D) return static_cast<int>(scan[c]);
            else if constexpr (cls == TX_CLASS_VERT) return c;
            else return ((c & (height - 1)) << bwl) | (c >> bhl);
        };
        auto& base_cdf = cdf_.coeff_base[r.size_ctx][r.ptype];
        auto& br_cdf = cdf_.coeff_br[std::min(r.size_ctx, 3)][r.ptype];
        const auto& ctx_offset = tab::coeff_base_ctx_offset[r.tx];
        for (int c = eob - 1; c >= 0; --c) {
            const int pos = position(c), row = pos >> bwl, col = pos & (width - 1);
            uint8_t* l = levels + pos + row * 4;
            int level;
            if (c == eob - 1) {
                const int ctx = c == 0 ? 0 : c <= (width * height) >> 3 ? 1 : c <= (width * height) >> 2 ? 2 : 3;
                level = sd_.symbol<3>(cdf_.coeff_base_eob[r.size_ctx][r.ptype][ctx]) + 1;
            } else {
                const auto at = [&](int dr, int dc) __attribute__((always_inline)) { return std::min<int>(l[dr * stride + dc], 3); };
                int mag = at(0, 1) + at(1, 0), ctx;
                if constexpr (cls == TX_CLASS_2D) mag += at(1, 1) + at(0, 2) + at(2, 0);
                else if constexpr (cls == TX_CLASS_HORIZ) mag += at(0, 2) + at(0, 3) + at(0, 4);
                else mag += at(2, 0) + at(3, 0) + at(4, 0);
                ctx = std::min((mag + 1) >> 1, 4);
                if constexpr (cls == TX_CLASS_2D) ctx = pos ? ctx + ctx_offset[std::min(row, 4)][std::min(col, 4)] : 0;
                else ctx += 26 + 5 * std::min(cls == TX_CLASS_VERT ? row : col, 2);
                level = sd_.symbol<4>(base_cdf[ctx]);
            }
            if (level > 2) {
                int mag = l[1] + l[stride];
                if constexpr (cls == TX_CLASS_2D) mag += l[stride + 1];
                else if constexpr (cls == TX_CLASS_HORIZ) mag += l[2];
                else mag += l[2 * stride];
                int ctx = std::min((mag + 1) >> 1, 6);
                if (pos) ctx += (cls == TX_CLASS_2D ? row < 2 && col < 2 : cls == TX_CLASS_HORIZ ? col == 0 : row == 0) ? 7 : 14;
                for (int i = 0; i < 4; ++i) {
                    const int more = sd_.symbol<4>(br_cdf[ctx]);
                    level += more;
                    if (more < 3) break;
                }
            }
            *l = static_cast<uint8_t>(level);
        }

        // Signs and the rest of large levels, dequantized at once
        const int bd = seq_.bit_depth, limit = 1 << (7 + bd);
        const int down = r.tx == TX_64X64 || r.tx == TX_32X64 || r.tx == TX_64X32 ? 2
                         : r.tx == TX_32X32 || r.tx == TX_16X32 || r.tx == TX_32X16 || r.tx == TX_16X64 || r.tx == TX_64X16;
        const bool matrix = hdr_.qmatrix && r.type < IDTX && hdr_.qm_level[r.plane] < 15 && !r.lossless;
        const uint8_t* qm = matrix ? frame_->qmatrix_[r.plane][r.tx].data() : nullptr;
        use_.qmatrix += matrix;
        const int* quant = quant_[r.segment][r.plane];
        int max_row = 0, max_col = 0, sum = 0;
        uint64_t total = 0;
        for (int c = 0; c < eob; ++c) {
            const int pos = position(c), row = pos >> bwl, col = pos & (width - 1);
            uint32_t level = levels[pos + row * 4];
            if (!level) continue;
            const bool sign = c ? sd_.bit() : sd_.boolean(cdf_.dc_sign[r.ptype][r.dc_ctx]);
            if (level > 14) {
                int length = 1;
                while (!sd_.bit())
                    if (++length > 20) return false;
                level = (1u << (length - 1)) + static_cast<uint32_t>(sd_.literal(length - 1)) + 14;
            }
            if (!pos) dc_category = sign ? 1 : 2;
            level &= 0xfffff;
            sum = std::min(63, sum + static_cast<int>(level));
            uint32_t q = static_cast<uint32_t>(quant[pos != 0]);
            if (qm) q = (q * qm[pos] + 16) >> 5;
            const int v = static_cast<int>((static_cast<uint64_t>(level) * q & 0xffffff) >> down);
            const int dq = sign ? std::max(-v, -limit) : std::min(v, limit - 1);
            coef_[col * height + row] = dq;
            total += static_cast<uint32_t>(std::abs(dq));
            max_row = std::max(max_row, row);
            max_col = std::max(max_col, col);
        }
        level_sum = sum;
        if (r.lossless) inverse_wht_add(r.dst, r.stride, coef_, max_px_);
        else inverse_transform_add(r.dst, r.stride, coef_, r.tx, r.type, max_row + 1, max_col + 1, total, bd);
        std::memset(coef_, 0, static_cast<size_t>((max_col + 1) * height) * sizeof(coef_[0]));
        return true;
    }

    // ------------------------------------------------------------------------
    // Parameters of the loop restoration (sections 5.11.57 and 5.11.58)
    // ------------------------------------------------------------------------
    void read_restoration(int r, int c, int size4) {
        for (int p = 0; p < planes_; ++p) {
            if (hdr_.lr_type[p] == RESTORE_NONE) continue;
            const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0, unit = 1 << hdr_.lr_size_log2[p];
            const bool scaled = hdr_.width != hdr_.upscaled_width;
            const int num = (4 >> sx) * (scaled ? hdr_.superres_denom : 1), den = unit * (scaled ? 8 : 1);
            const auto row_at = [&](int v) { return std::min(unit_rows_[p], (v * (4 >> sy) + unit - 1) / unit); };
            const auto col_at = [&](int v) { return std::min(unit_cols_[p], (v * num + den - 1) / den); };
            for (int y = row_at(r); y < row_at(r + size4); ++y)
                for (int x = col_at(c); x < col_at(c + size4); ++x) read_restoration_unit(p, frame_->units_[p][static_cast<size_t>(y * unit_cols_[p] + x)]);
        }
    }

    void read_restoration_unit(int p, RestorationUnit& u) {
        if (hdr_.lr_type[p] == RESTORE_WIENER) u.type = sd_.boolean(cdf_.use_wiener) ? RESTORE_WIENER : RESTORE_NONE;
        else if (hdr_.lr_type[p] == RESTORE_SGRPROJ) u.type = sd_.boolean(cdf_.use_sgrproj) ? RESTORE_SGRPROJ : RESTORE_NONE;
        else u.type = static_cast<RestorationType>(sd_.symbol<3>(cdf_.restoration_type));
        RestorationUnit& ref = lr_ref_[p];
        if (u.type == RESTORE_WIENER) {
            static constexpr int kMin[3] = {-5, -23, -17}, kMax[3] = {10, 8, 46};
            for (int pass = 0; pass < 2; ++pass) {
                for (int i = p ? 1 : 0; i < 3; ++i)
                    ref.wiener[pass][i] = static_cast<int8_t>(read_subexp(kMin[i], kMax[i] + 1, i + 1, ref.wiener[pass][i]));
                std::memcpy(u.wiener[pass], ref.wiener[pass], sizeof(u.wiener[pass]));
                if (p) u.wiener[pass][0] = 0;
            }
            ++use_.wiener;
        } else if (u.type == RESTORE_SGRPROJ) {
            static constexpr int kMin[2] = {-96, -32}, kMax[2] = {31, 95};
            u.set = static_cast<uint8_t>(sd_.literal(4));
            for (int i = 0; i < 2; ++i) {
                int v = i ? std::clamp(128 - ref.xqd[0], kMin[1], kMax[1]) : 0;
                if (tab::sgr_params[u.set][i * 2]) v = read_subexp(kMin[i], kMax[i] + 1, 4, ref.xqd[i]);
                ref.xqd[i] = u.xqd[i] = static_cast<int8_t>(v);
            }
            ++use_.sgrproj;
        }
    }

    int read_subexp(int low, int high, int k, int ref) {
        const auto recenter = [](int r, int v) { return v > 2 * r ? v : v & 1 ? r - ((v + 1) >> 1) : r + (v >> 1); };
        const int count = high - low;
        int mk = 0, v = 0;
        for (int i = 0;; ++i) {
            const int bits = i ? k + i - 1 : k;
            if (count <= mk + 3 * (1 << bits)) {
                v = sd_.uniform(count - mk) + mk;
                break;
            }
            if (!sd_.bit()) {
                v = sd_.literal(bits) + mk;
                break;
            }
            mk += 1 << bits;
        }
        const int r = ref - low;
        return low + (2 * r <= count ? recenter(r, v) : count - 1 - recenter(count - 1 - r, v));
    }

    // ------------------------------------------------------------------------
    // Filters of the whole frame
    // ------------------------------------------------------------------------
    void filter_frame() {
        Picture& pic = *cur_;
        if (hdr_.lf_level[0] || hdr_.lf_level[1]) deblock();
        bool cdef = false, restore = false;
        for (const auto& c : hdr_.cdef_strength)
            for (const auto& s : c) cdef = cdef || s[0] || s[1];
        for (const RestorationType t : hdr_.lr_type) restore = restore || t != RESTORE_NONE;
        // Each step reads the result of the one before, the restoration the deblocked samples as well
        Plane* deblocked = pic.planes;
        Plane* filtered = pic.planes;
        if (cdef) {
            for (int p = 0; p < planes_; ++p) {
                const Plane& src = pic.planes[p];
                Plane& dst = cdef_[p];
                dst.width = src.width;
                dst.height = src.height;
                dst.stride = src.stride;
                dst.data.resize(src.data.size());
            }
            apply_cdef(restore);
            if (restore) filtered = cdef_;
        }
        if (hdr_.width != hdr_.upscaled_width) {
            if (restore && cdef) upscale(deblocked);
            upscale(filtered);
        }
        for (int p = 0; p < planes_; ++p) {
            if (hdr_.lr_type[p] != RESTORE_NONE) {
                restore_plane(p, deblocked[p], filtered[p], restored_);
                std::swap(pic.planes[p], restored_);
            } else if (filtered == cdef_) {
                std::swap(pic.planes[p], cdef_[p]);
            }
        }
    }

    // Section 7.14.4
    int filter_level(const ModeInfo& m, int i) const {
        int level = hdr_.lf_level[i];
        if (hdr_.delta_lf) level = std::clamp(level + m.delta_lf[hdr_.delta_lf_multi ? i : 0], 0, 63);
        if (hdr_.seg_active(m.segment_id, SEG_ALT_LF + i)) level = std::clamp(level + hdr_.seg_data[m.segment_id][SEG_ALT_LF + i], 0, 63);
        if (hdr_.lf_delta) level = std::clamp(level + hdr_.lf_ref_deltas[INTRA_FRAME] * (1 << (level >> 5)), 0, 63);
        return level;
    }

    // Sections 7.14.2 and 7.14.3. Returns the taps, 0 is no edge. All blocks are intra ones here, and have edges at
    // every transform; skipped inter blocks would have them only at the edges of the block.
    int find_edge(int p, bool vertical, int row, int col, int& level, int& next) {
        const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
        const auto& log2 = vertical ? tab::tx_w_log2 : tab::tx_h_log2;
        const uint8_t* tx = lf_tx_size_[p > 0].data() + static_cast<size_t>(row >> sy) * static_cast<size_t>(mi_stride_) + (col >> sx);
        const int size = log2[*tx], pos = (vertical ? col >> sx : row >> sy) * 4;
        // Transforms are aligned to their size. Advance to the first
        // boundary in either half of the eight-sample filter.
        const int mask = (1 << size) - 1;
        next = std::min(next, ((pos | mask) + 1) >> 2);
        if (pos & mask) return 0;
        const int prev = log2[vertical ? tx[-1] : tx[-mi_stride_]], i = p ? p + 1 : vertical ? 0 : 1;
        level = filter_level(mode_info(row | sy, col | sx), i);
        if (!level) level = filter_level(vertical ? mode_info(row | sy, (col | sx) - (1 << sx)) : mode_info((row | sy) - (1 << sy), col | sx), i);
        if (!level) return 0;
        const int base = std::min(size, prev);
        return base == 2 ? 4 : p ? 6 : base == 3 ? 8 : 14;
    }

    void deblock() {
        const int bd = seq_.bit_depth, sharp = hdr_.lf_sharpness, shift = sharp > 4 ? 2 : sharp > 0;
        int limits[64];
        for (int l = 0; l < 64; ++l) limits[l] = std::max(1, sharp ? std::min(9 - sharp, l >> shift) : l >> shift);
        const auto pair = [&](int a, int b) {
            const int16_t x = static_cast<int16_t>(a * (1 << (bd - 8))), y = static_cast<int16_t>(b * (1 << (bd - 8)));
            return I16x8{x, x, x, x, y, y, y, y};
        };
        const auto run = [&](int p, bool vertical, Px* s, ptrdiff_t stride, int taps, int count, int a, int b) {
            const EdgeLimits e{pair(limits[a], limits[b]), pair(2 * (a + 2) + limits[a], 2 * (b + 2) + limits[b]), pair(a >> 4, b >> 4)};
            if (taps == 4) filter_edge_samples<4>(s, stride, vertical, count, e, bd);
            else if (p) filter_edge_samples<6>(s, stride, vertical, count, e, bd);
            else if (taps == 8) filter_edge_samples<8>(s, stride, vertical, count, e, bd);
            else filter_edge_samples<14>(s, stride, vertical, count, e, bd);
        };
        const int cols = static_cast<int>((hdr_.width + 3) / 4), rows = static_cast<int>((hdr_.height + 3) / 4);
        // Vertical edges only touch their own rows. Once they are complete,
        // horizontal edges can be filtered independently in column bands.
        const auto pass = [&](bool vertical) {
            workers_.run([&](int index, int count) {
                const int bands = ((vertical ? rows : cols) + 15) / 16;
                const int first = 16 * (bands * index / count), last = 16 * (bands * (index + 1) / count);
                for (int p = 0; p < planes_; ++p) {
                    if (p && !hdr_.lf_level[p + 1]) continue;
                    const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
                    Plane& plane = cur_->planes[p];
                    const int limit = std::min(last, vertical ? rows : cols);
                    const int across = vertical ? cols : rows;
                    const int along_shift = vertical ? sy : sx, across_shift = vertical ? sx : sy;
                    for (int line = first; line < limit; line += 2 << along_shift) {
                        const int second = line + (1 << along_shift);
                        for (int pos = 1; (pos << across_shift) < across;) {
                            const int offset = pos << across_shift;
                            const int r = vertical ? line : offset, c = vertical ? offset : line;
                            const int r2 = vertical ? second : r, c2 = vertical ? c : second;
                            int a = 0, b = 0;
                            int next = across;
                            const int ta = find_edge(p, vertical, r, c, a, next);
                            const int tb = second < limit ? find_edge(p, vertical, r2, c2, b, next) : 0;
                            pos = next;
                            if (!ta && !tb) continue;
                            Px *s = plane.at((c >> sx) * 4, (r >> sy) * 4), *t = plane.at((c2 >> sx) * 4, (r2 >> sy) * 4);
                            if (ta == tb) {
                                run(p, vertical, s, plane.stride, ta, 8, a, b);
                            } else {
                                if (ta) run(p, vertical, s, plane.stride, ta, 4, a, a);
                                if (tb) run(p, vertical, t, plane.stride, tb, 4, b, b);
                            }
                        }
                    }
                }
            });
        };
        pass(true);
        pass(false);
    }

    // Section 7.15. Restoration needs the unfiltered picture too.
    // Otherwise commit just the filtered blocks after all input reads.
    struct CdefBlock { int plane, x, y; };
    std::vector<CdefBlock> changes_[VideoWorkers::kMax];

    void apply_cdef(bool restore) {
        const int w = hdr_.mi_cols * 4, h = hdr_.mi_rows * 4, bd = seq_.bit_depth;
        for (int p = 0; p < planes_; ++p) {
            Plane& s = cur_->planes[p];
            const int pw = p ? w >> seq_.ss_x : w, ph = p ? h >> seq_.ss_y : h;
            for (int y = -2; y < ph + 2; ++y) {
                if (y < 0 || y >= ph) {
                    std::fill(s.at(-2, y), s.at(pw + 2, y), kCdefUnavailable);
                } else {
                    for (const int x : {-2, -1, pw, pw + 1}) *s.at(x, y) = kCdefUnavailable;
                }
            }
        }
        uint32_t totals[VideoWorkers::kMax] = {};
        workers_.run([&](int index, int count) {
            const int first = 2 * ((hdr_.mi_rows / 2) * index / count);
            const int end = 2 * ((hdr_.mi_rows / 2) * (index + 1) / count);
            auto& changes = changes_[index];
            changes.clear();
            // Preserve skipped blocks if a separate output is needed.
            if (restore) {
                for (int p = 0; p < planes_; ++p) {
                    const int pw = p ? w >> seq_.ss_x : w, sy = p ? seq_.ss_y : 0;
                    for (int y = (first * 4) >> sy; y < (end * 4) >> sy; ++y) {
                        Px* out = cdef_[p].at(0, y);
                        std::memcpy(out, cur_->planes[p].at(0, y), size_t(pw) * sizeof(Px));
                        std::fill_n(out + pw, 8, Px{});
                    }
                }
            }
            uint32_t filtered = 0;
            for (int r = first; r < end; r += 2) {
                for (int c = 0; c < hdr_.mi_cols; c += 2) {
                    const int idx = cdef_idx_[static_cast<size_t>(r >> 4) * static_cast<size_t>(cdef_cols_) + static_cast<size_t>(c >> 4)];
                    if (idx < 0) continue;
                    const ModeInfo *m = &mode_info(r, c), *n = m + mi_stride_;
                    if (m[0].skip && m[1].skip && n[0].skip && n[1].skip) continue;
                    const uint8_t *luma = hdr_.cdef_strength[0][idx], *chroma = hdr_.cdef_strength[1][idx];
                    int dir = 0, var = 0;
                    if (luma[0] || chroma[0]) dir = cdef_direction(cur_->planes[0].at(c * 4, r * 4), cur_->planes[0].stride, bd, var);
                    for (int p = 0; p < planes_; ++p) {
                        const uint8_t* strength = p ? chroma : luma;
                        const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
                        int pri = strength[0] << (bd - 8);
                        const int sec = strength[1] << (bd - 8);
                        const int d = !pri ? 0 : p ? tab::cdef_uv_dir[sx][sy][dir] : dir;
                        if (!p) pri = var ? (pri * (4 + std::min(floor_log2(static_cast<uint32_t>(var >> 6)), 12)) + 8) >> 4 : 0;
                        if (!pri && !sec) continue;
                        const int x = (c * 4) >> sx, y = (r * 4) >> sy;
                        cdef_filter(cdef_[p].at(x, y), cdef_[p].stride, cur_->planes[p].at(x, y), cur_->planes[p].stride, 8 >> sx, 8 >> sy, pri, sec,
                                    hdr_.cdef_damping + bd - 8 - (p > 0), d, bd);
                        if (!restore) changes.push_back({p, x, y});
                        ++filtered;
                    }
                }
            }
            totals[index] = filtered;
        });
        for (uint32_t n : totals) use_.cdef += n;
        if (restore) return;
        workers_.run([&](int index, int count) {
            for (const auto& b : changes_[index]) {
                const int p = b.plane;
                const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
                for (int y = b.y; y < b.y + (8 >> sy); ++y) {
                    Px* dst = cur_->planes[p].at(b.x, y);
                    const Px* src = cdef_[p].at(b.x, y);
                    if (sx) store4(dst, load4(src));
                    else store(dst, load<I16x8>(src));
                }
            }
            // Keep the unavailable markers out of vector tails on RGB conversion.
            for (int p = 0; p < planes_; ++p) {
                const int pw = p ? w >> seq_.ss_x : w, ph = p ? h >> seq_.ss_y : h;
                for (int y = ph * index / count; y < ph * (index + 1) / count; ++y) {
                    Px* tail = cur_->planes[p].at(pw, y);
                    tail[0] = tail[1] = 0;
                }
            }
        });
    }

    void upscale(Plane* planes) {
        for (int p = 0; p < planes_; ++p) {
            const int sx = p ? seq_.ss_x : 0, sy = p ? seq_.ss_y : 0;
            const int src_w = static_cast<int>((hdr_.width + static_cast<uint32_t>(sx)) >> sx), dst_w = cur_->plane_width(p);
            upscaled_.allocate((dst_w + 15) & ~15, planes[p].height);
            for (int y = 0; y < (static_cast<int>(hdr_.height) + sy) >> sy; ++y)
                upscale_row(upscaled_.at(0, y), planes[p].at(0, y), src_w, dst_w, (hdr_.mi_cols >> sx) * 4 - 1, max_px_);
            std::swap(planes[p], upscaled_);
        }
    }

    // Section 7.17
    void restore_plane(int p, const Plane& deblocked, const Plane& filtered, Plane& out) {
        const int sy = p ? seq_.ss_y : 0, w = cur_->plane_width(p), h = cur_->plane_height(p), bd = seq_.bit_depth;
        const int log2 = hdr_.lr_size_log2[p], step = std::min(64, 1 << log2);
        out.allocate(filtered.width, filtered.height);
        const auto block = std::make_unique<RestorationBlock>();
        for (int y0 = 0, stripe = 0; y0 < h; ++stripe) {
            const int start = (stripe * 64 - 8) >> sy, end = std::min(h, start + (64 >> sy)), bh = end - y0;
            const int unit_row = std::min(unit_rows_[p] - 1, (y0 + (8 >> sy)) >> log2);
            const Px* rows[64 + 6];
            for (int i = -3; i < bh + 3; ++i) {
                const int y = std::clamp(y0 + i, 0, h - 1);
                const bool outside = y < start || y >= start + (64 >> sy);
                rows[i + 3] = (outside ? deblocked : filtered).at(0, std::clamp(y, start - 2, start + (64 >> sy) + 1));
            }
            for (int x0 = 0; x0 < w; x0 += step) {
                const int bw = std::min(step, w - x0);
                const RestorationUnit& u = units_[p][static_cast<size_t>(unit_row * unit_cols_[p] + std::min(unit_cols_[p] - 1, x0 >> log2))];
                if (u.type == RESTORE_NONE) {
                    for (int i = 0; i < bh; ++i) std::memcpy(out.at(x0, y0 + i), filtered.at(x0, y0 + i), static_cast<size_t>(bw) * sizeof(Px));
                    continue;
                }
                const int from = -4, to = ((bw + 7) & ~7) + 4, first = std::max(from, -x0), last = std::min(to, w - x0);
                for (int i = -3; i < bh + 3; ++i) {
                    Px* d = block->at(0, i);
                    const Px* s = rows[i + 3] + x0;
                    std::memcpy(d + first, s + first, static_cast<size_t>(last - first) * sizeof(Px));
                    std::fill(d + from, d + first, s[first]);
                    std::fill(d + last, d + to, s[last - 1]);
                }
                Px* dst = out.at(x0, y0);
                if (u.type == RESTORE_WIENER) restore_wiener(dst, out.stride, *block, bw, bh, u.wiener[0], u.wiener[1], bd);
                else restore_self_guided(dst, out.stride, *block, bw, bh, u.set, u.xqd, bd);
            }
            y0 = end;
        }
    }

    // ------------------------------------------------------------------------
    // State
    // ------------------------------------------------------------------------
    SequenceHeader seq_;
    FrameHeader hdr_;
    bool have_seq_ = false, have_frame_ = false;
    int pictures_ = 0; // of this packet
    std::vector<std::unique_ptr<Picture>> pool_;
    Picture* slots_[8] = {};
    Picture* cur_ = nullptr;
    const Picture* last_shown_ = nullptr; // keep the output alive through trailing hidden pictures
    Picture grain_picture_;
    Plane cdef_[3], upscaled_, restored_;

    // Of the frame
    std::vector<ModeInfo> mi_;
    int mi_stride_ = 0, planes_ = 3, max_px_ = 255, next_tile_ = 0;
    std::vector<uint8_t> lf_tx_size_[2]; // luma and chroma
    std::vector<int8_t> cdef_idx_;
    int cdef_cols_ = 0;
    std::vector<RestorationUnit> units_[3];
    int unit_cols_[3] = {}, unit_rows_[3] = {};
    std::vector<uint8_t> qmatrix_[3][TX_SIZES_ALL];
    std::vector<uint8_t> above_level_[3], above_dc_[3];
    std::vector<uint16_t> above_palette_[2];
    Usage use_;

    VideoWorkers workers_;
    Decoder* frame_ = this;
    std::unique_ptr<Decoder> tile_decoders_[VideoWorkers::kMax - 1];
    std::vector<Tile> tiles_;

    // Of the tile
    SymbolDecoder sd_;
    Cdfs cdf_;
    int row_start_ = 0, row_end_ = 0, col_start_ = 0, col_end_ = 0;
    int qindex_ = 0, quant_[8][3][2] = {};
    bool read_deltas_ = false;
    int8_t delta_lf_[4] = {};
    RestorationUnit lr_ref_[3];
    uint8_t left_level_[3][32 + 16] = {}, left_dc_[3][32 + 16] = {};
    uint8_t decoded_[3][34][34] = {};
    uint16_t left_palette_[2][32][8] = {};

    // Of the block
    uint16_t palette_[3][8] = {};
    uint8_t color_map_[2][64 * 64] = {};
    uint8_t tx_types_[32][32] = {};
    int16_t cfl_luma_[32 * 32] = {};
    int cfl_average_ = 0;
    alignas(16) int32_t coef_[32 * 32] = {};
};

} // namespace av1_detail

class Av1VideoDecoder final : public VideoDecoder {
public:
    bool open(const StreamInfo& stream) override {
        if (stream.codec != CodecId::Av1) return false;
        reset();
        // The av1C box can hold the sequence header behind its 4 bytes
        const auto& extra = stream.extradata;
        if (extra.size() > 4 && (extra[0] & 0x7f) == 1)
            decoder_.decode(extra.data() + 4, extra.size() - 4, [](const av1_detail::Picture&) {});
        return true;
    }

    // Color description of the container (AVIF colr box of type nclx), it has precedence over the one of the stream
    void set_container_color_config(uint8_t primaries, uint8_t transfer, uint8_t matrix, bool full_range) {
        has_container_color_ = true;
        container_color_ = {primaries, transfer, matrix, full_range};
    }

    void reset() override { decoder_.reset(); }

    // Borrow the last displayed picture until the next decode or reset.
    // Consumers that accept native planes can skip RGB conversion altogether.
    using Picture = av1_detail::Picture;
    // A valid packet may update the decoder without displaying anything.
    bool decode_native(const Packet& pkt, const Picture*& shown) {
        shown = nullptr;
        const Picture* last = nullptr;
        if (!decoder_.decode(pkt.data.data(), pkt.data.size(), [&](const Picture& p) { last = &p; })) return false;
        shown = last;
        return true;
    }

    bool decode(const Packet& pkt, VideoFrame& out) override {
        const Picture* p;
        if (!decode_native(pkt, p) || !p) return false;
        out.pts_us = pkt.pts_us;
        out.duration_us = pkt.duration_us;
        out.width = static_cast<uint32_t>(p->width);
        out.height = static_cast<uint32_t>(p->height);
        out.format = PixelFormat::Rgba8;
        out.rgba.resize(static_cast<size_t>(p->width) * static_cast<size_t>(p->height) * 4);
        convert_rgba(*p, out.rgba.data(), 4 * p->width);
        return out.valid();
    }

    const av1_detail::Decoder& decoder() const { return decoder_; }

    // The caller supplies at least width * 4 writable bytes per row.
    void convert_rgba(const Picture& p, uint8_t* pixels, ptrdiff_t stride) {
        convert(p, {pixels, stride, nullptr});
    }

    void convert_bgra(const Picture& p, uint8_t* const* rows) {
        convert(p, {nullptr, 0, rows});
    }

private:
    void convert(const Picture& p, av1_detail::RgbTarget target) {
        const av1_detail::ColorInfo& c = has_container_color_ && container_color_.matrix != 2 ? container_color_ : p.color;
        av1_detail::RgbSource s{{}, {}, p.width, p.height, p.bit_depth, p.ss_x, p.ss_y, p.mono};
        for (int i = 0; i < p.plane_count(); ++i) {
            s.plane[i] = p.planes[i].at(0, 0);
            s.stride[i] = p.planes[i].stride;
        }
        // GBR needs all samples of the chroma planes.
        const int matrix = c.matrix == 0 && (p.ss_x || p.ss_y) ? 2 : c.matrix;
        const av1_detail::RgbMatrix m(c.primaries, matrix, c.full_range, p.bit_depth, p.mono);
        decoder_.workers().run([&](int i, int n) {
            av1_detail::convert_rows(s, m, target, p.height * i / n, p.height * (i + 1) / n);
        });
    }

    av1_detail::Decoder decoder_;
    bool has_container_color_ = false;
    av1_detail::ColorInfo container_color_;
};

} // namespace media
