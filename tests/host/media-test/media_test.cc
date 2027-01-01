// Host unit test suite for krnl/lib/media (image, demux, audio, video, pipeline)
// Copyright (C) 2026-2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "media/video_queue.h"
#include "media/media.h"
#include "media/codec_mux.h"
#include "common/pcm_convert.h"
#include "media/codec.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace usr {
void* malloc(size_t n) { return ::malloc(n); }
void free(void* p) { ::free(p); }
} // namespace usr

namespace {

int g_pass = 0, g_fail = 0;

#define CHECK(expr) do { \
    if (expr) { ++g_pass; } \
    else { ++g_fail; std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #expr); } \
} while (0)

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    uint8_t b[4]; abi::wr_be32(b, x); v.insert(v.end(), b, b + 4);
}
void push_le16(std::vector<uint8_t>& v, uint16_t x) {
    uint8_t b[2]; abi::wr_le16(b, x); v.insert(v.end(), b, b + 2);
}
void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    uint8_t b[4]; abi::wr_le32(b, x); v.insert(v.end(), b, b + 4);
}
void push_le64(std::vector<uint8_t>& v, uint64_t x) {
    uint8_t b[8]; abi::wr_le64(b, x); v.insert(v.end(), b, b + 8);
}
void push_str(std::vector<uint8_t>& v, const char* s) {
    v.insert(v.end(), reinterpret_cast<const uint8_t*>(s), reinterpret_cast<const uint8_t*>(s) + std::strlen(s));
}

std::vector<uint8_t> make_box(const char type[5], const std::vector<uint8_t>& body) {
    std::vector<uint8_t> out;
    push_be32(out, static_cast<uint32_t>(8 + body.size()));
    push_str(out, type);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

void test_image_codecs_and_prober() {
    // 1. QOI lossless encode -> probe -> decode round-trip
    const uint32_t w = 8, h = 4;
    std::vector<uint8_t> src(w * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            size_t i = (y * w + x) * 4;
            src[i + 0] = static_cast<uint8_t>(x * 30 + y * 10);
            src[i + 1] = static_cast<uint8_t>(200 - x * 15);
            src[i + 2] = static_cast<uint8_t>(y * 60);
            src[i + 3] = (x == 0) ? 128 : 255;
        }
    }
    std::vector<uint8_t> qoi;
    CHECK(media::encode_qoi(src.data(), w, h, qoi));
    media::ImageInfo info{};
    CHECK(media::probe_image(qoi.data(), qoi.size(), info));
    CHECK(info.codec == media::CodecId::Qoi && info.width == w && info.height == h && info.has_alpha);

    media::ImageFrame decoded;
    media::CodecId det = media::CodecId::Unknown;
    CHECK(media::decode_image(qoi.data(), qoi.size(), decoded, &det));
    CHECK(det == media::CodecId::Qoi && decoded.valid() && decoded.pixels == src);

    // 2. PNG encode -> probe -> decode via media::
    std::vector<uint8_t> png;
    CHECK(usr::encode_png_rgba(static_cast<int>(w), static_cast<int>(h), src.data(), png));
    CHECK(media::probe_image(png.data(), png.size(), info));
    CHECK(info.codec == media::CodecId::Png && info.width == w && info.height == h && info.has_alpha);
    CHECK(media::decode_image(png.data(), png.size(), decoded));
    CHECK(decoded.pixels == src);

    // 3. P5 PGM grayscale probe + decode
    std::vector<uint8_t> pgm;
    push_str(pgm, "P5\n2 2\n255\n");
    pgm.push_back(10); pgm.push_back(100); pgm.push_back(200); pgm.push_back(255);
    CHECK(media::probe_image(pgm.data(), pgm.size(), info));
    CHECK(info.codec == media::CodecId::Pnm && info.width == 2 && info.height == 2);
    CHECK(media::decode_image(pgm.data(), pgm.size(), decoded));
    CHECK(decoded.pixels[0] == 10 && decoded.pixels[4] == 100 && decoded.pixels[8] == 200 && decoded.pixels[12] == 255);
}

void test_wav_demux_decode_and_resample() {
    // Build a 16-bit mono 24kHz WAV with 480 samples (20ms) sine wave
    const uint32_t sr = 24000, ch = 1, nframes = 480;
    std::vector<uint8_t> wav;
    push_str(wav, "RIFF");
    push_le32(wav, 36 + nframes * 2);
    push_str(wav, "WAVE");
    push_str(wav, "fmt ");
    push_le32(wav, 16);
    push_le16(wav, 1);         // PCM
    push_le16(wav, ch);
    push_le32(wav, sr);
    push_le32(wav, sr * ch * 2);
    push_le16(wav, ch * 2);
    push_le16(wav, 16);
    push_str(wav, "data");
    push_le32(wav, nframes * 2);
    for (uint32_t i = 0; i < nframes; ++i) {
        int16_t s = static_cast<int16_t>(std::sin(2.0 * 3.1415926535 * 440.0 * i / sr) * 16384.0);
        push_le16(wav, static_cast<uint16_t>(s));
    }

    media::MediaPipeline pipe;
    CHECK(pipe.open(wav.data(), wav.size()));
    CHECK(pipe.container() == media::ContainerId::Wav);
    CHECK(pipe.audio_stream() != nullptr && pipe.audio_stream()->codec == media::CodecId::PcmS16LE);
    CHECK(pipe.duration_us() == 20000);

    media::AudioFrame af;
    CHECK(pipe.decode_all_audio(af, 48000, 2, 0.5f));
    CHECK(af.sample_rate == 48000 && af.channels == 2 && af.frames == 960);
    // Verify stereo upmix duplicated mono channels & gain scaled peak to ~0.25
    CHECK(std::fabs(af.samples[20] - af.samples[21]) < 1e-5f);
    std::vector<int16_t> s16;
    af.to_s16le(s16);
    CHECK(s16.size() == 960 * 2);

    // G.711 u-law / A-law direct decoder check
    media::StreamInfo ulaw_st;
    ulaw_st.type = media::MediaType::Audio;
    ulaw_st.codec = media::CodecId::PcmMulaw;
    ulaw_st.sample_rate = 8000;
    ulaw_st.channels = 1;
    auto udec = media::create_audio_decoder(ulaw_st);
    CHECK(udec != nullptr);
    media::Packet upkt;
    upkt.data = {0xFF, 0x7F, 0x80, 0x00};
    media::AudioFrame uaf;
    CHECK(udec->decode(upkt, uaf) && uaf.frames == 4);
    CHECK(std::fabs(uaf.samples[0]) < 0.01f && uaf.samples[2] > 0.9f && uaf.samples[3] < -0.9f);
}

void test_native_flac_demux_and_decode() {
    // Construct a valid RFC 9639 FLAC stream ("fLaC" + STREAMINFO + 1 frame with 2 channels mid-side:
    // ch0 = FIXED order 1 [100, 110, 120, 130], ch1 = CONSTANT 20 -> L=[110,120,130,140], R=[90,100,110,120])
    struct BitWriter {
        std::vector<uint8_t> bytes;
        uint8_t cur = 0;
        int bits = 0;
        void write(uint32_t val, int n) {
            for (int i = n - 1; i >= 0; --i) {
                cur = static_cast<uint8_t>((cur << 1) | ((val >> i) & 1u));
                if (++bits == 8) { bytes.push_back(cur); cur = 0; bits = 0; }
            }
        }
        void write_unary(uint32_t q) {
            for (uint32_t i = 0; i < q; ++i) write(0, 1);
            write(1, 1);
        }
        void flush() { if (bits > 0) { cur <<= (8 - bits); bytes.push_back(cur); cur = 0; bits = 0; } }
    };

    std::vector<uint8_t> flac;
    push_str(flac, "fLaC");
    // Metadata block header: last=1, type=0 (STREAMINFO), len=34
    flac.push_back(0x80); flac.push_back(0x00); flac.push_back(0x00); flac.push_back(34);
    std::vector<uint8_t> si(34, 0);
    // min/max blocksize = 4
    si[1] = 4; si[3] = 4;
    // sample_rate=44100 (0x0AC44), channels=2 (stored as 1), bps=16 (stored as 15), total_samples=4
    uint32_t sr = 44100, ch_m1 = 1, bps_m1 = 15;
    uint32_t packed = (sr << 4) | (ch_m1 << 1) | ((bps_m1 >> 4) & 1u);
    si[10] = static_cast<uint8_t>((packed >> 16) & 0xFF);
    si[11] = static_cast<uint8_t>((packed >> 8) & 0xFF);
    si[12] = static_cast<uint8_t>(packed & 0xFF);
    si[13] = static_cast<uint8_t>((bps_m1 & 0x0F) << 4);
    si[17] = 4; // total_samples = 4
    flac.insert(flac.end(), si.begin(), si.end());

    BitWriter bw;
    bw.write(0x3FFE, 14); // sync
    bw.write(0, 1);       // reserved
    bw.write(0, 1);       // fixed block size
    bw.write(6, 4);       // block size = 8-bit end-of-header + 1
    bw.write(9, 4);       // 44100 Hz
    bw.write(10, 4);      // mid-side stereo
    bw.write(4, 3);       // 16 bps
    bw.write(0, 1);       // reserved
    bw.write(0, 8);       // frame number 0
    bw.write(3, 8);       // block_size - 1 = 3 -> 4 samples
    bw.write(0, 8);       // CRC-8 placeholder

    // Subframe 0 (mid, 16-bit): FIXED order 1, warm-up = 100, residuals = [10, 10, 10]
    bw.write(0, 1);       // zero pad
    bw.write(9, 6);       // FIXED order 1 (8 + 1)
    bw.write(0, 1);       // no wasted bits
    bw.write(100, 16);    // warm-up sample
    bw.write(0, 2);       // Rice method 0
    bw.write(0, 4);       // partition order 0 (1 partition)
    bw.write(3, 4);       // Rice param k = 3 (zigzag(10) = 20 -> q = 2, r = 4)
    for (int i = 0; i < 3; ++i) { bw.write_unary(2); bw.write(4, 3); }

    // Subframe 1 (side, 17-bit because mid-side!): CONSTANT = 20
    bw.write(0, 1);       // zero pad
    bw.write(0, 6);       // CONSTANT
    bw.write(0, 1);       // no wasted bits
    bw.write(20, 17);     // constant side value = 20

    bw.flush();
    bw.write(0, 16);      // CRC-16 footer
    flac.insert(flac.end(), bw.bytes.begin(), bw.bytes.end());

    media::MediaPipeline pipe;
    CHECK(pipe.open(flac.data(), flac.size()));
    CHECK(pipe.container() == media::ContainerId::Flac);
    CHECK(pipe.audio_stream() && pipe.audio_stream()->sample_rate == 44100 && pipe.audio_stream()->channels == 2);

    media::AudioFrame af;
    CHECK(pipe.decode_all_audio(af));
    CHECK(af.frames == 4 && af.channels == 2);
    const int expected_L[4] = {110, 120, 130, 140};
    const int expected_R[4] = {90, 100, 110, 120};
    for (int i = 0; i < 4; ++i) {
        int got_L = static_cast<int>(std::llround(af.samples[i * 2 + 0] * 32768.0f));
        int got_R = static_cast<int>(std::llround(af.samples[i * 2 + 1] * 32768.0f));
        CHECK(got_L == expected_L[i] && got_R == expected_R[i]);
    }
}

void test_mp4_webm_ogg_ivf_annexb_demuxers() {
    // 1. Synthetic MP4 (ftyp + moov(mvhd + trak(tkhd, mdia(mdhd, hdlr vide, minf(stbl)))) + mdat)
    std::vector<uint8_t> mp4;
    auto ftyp = make_box("ftyp", {'i','s','o','m', 0,0,0,0});
    mp4.insert(mp4.end(), ftyp.begin(), ftyp.end());

    std::vector<uint8_t> mvhd(100, 0);
    abi::wr_be32(mvhd.data() + 12, 1000); // timescale
    abi::wr_be32(mvhd.data() + 16, 2000); // duration 2s

    std::vector<uint8_t> tkhd(84, 0);
    abi::wr_be32(tkhd.data() + 12, 1); // track_id = 1

    std::vector<uint8_t> mdhd(24, 0);
    abi::wr_be32(mdhd.data() + 12, 90000);
    abi::wr_be32(mdhd.data() + 16, 90000);

    std::vector<uint8_t> hdlr(24, 0);
    std::memcpy(hdlr.data() + 8, "vide", 4);

    std::vector<uint8_t> avc1_body(78, 0);
    abi::wr_be16(avc1_body.data() + 24, 640);
    abi::wr_be16(avc1_body.data() + 26, 360);
    auto avcC = make_box("avcC", {1, 0x42, 0xC0, 0x1E});
    avc1_body.insert(avc1_body.end(), avcC.begin(), avcC.end());
    auto avc1 = make_box("avc1", avc1_body);

    std::vector<uint8_t> stsd_body(8, 0);
    abi::wr_be32(stsd_body.data() + 4, 1);
    stsd_body.insert(stsd_body.end(), avc1.begin(), avc1.end());

    std::vector<uint8_t> stts_body(16, 0);
    abi::wr_be32(stts_body.data() + 4, 1);
    abi::wr_be32(stts_body.data() + 8, 2);    // 2 samples
    abi::wr_be32(stts_body.data() + 12, 3000);

    std::vector<uint8_t> stsc_body(20, 0);
    abi::wr_be32(stsc_body.data() + 4, 1);
    abi::wr_be32(stsc_body.data() + 8, 1);
    abi::wr_be32(stsc_body.data() + 12, 2);
    abi::wr_be32(stsc_body.data() + 16, 1);

    std::vector<uint8_t> stsz_body(20, 0);
    abi::wr_be32(stsz_body.data() + 8, 2);
    abi::wr_be32(stsz_body.data() + 12, 4);
    abi::wr_be32(stsz_body.data() + 16, 4);

    std::vector<uint8_t> stss_body(12, 0);
    abi::wr_be32(stss_body.data() + 4, 1);
    abi::wr_be32(stss_body.data() + 8, 1); // sample 1 is keyframe

    // Compute exact mdat offset by assembling twice
    auto build_mp4 = [&](uint32_t mdat_payload_off) {
        std::vector<uint8_t> stco_body(12, 0);
        abi::wr_be32(stco_body.data() + 4, 1);
        abi::wr_be32(stco_body.data() + 8, mdat_payload_off);
        std::vector<uint8_t> stbl_b;
        for (auto& bx : {make_box("stsd", stsd_body), make_box("stts", stts_body),
                         make_box("stsc", stsc_body), make_box("stsz", stsz_body),
                         make_box("stco", stco_body), make_box("stss", stss_body)})
            stbl_b.insert(stbl_b.end(), bx.begin(), bx.end());
        auto minf = make_box("minf", make_box("stbl", stbl_b));
        std::vector<uint8_t> mdia_b;
        for (auto& bx : {make_box("mdhd", mdhd), make_box("hdlr", hdlr), minf})
            mdia_b.insert(mdia_b.end(), bx.begin(), bx.end());
        std::vector<uint8_t> trak_b;
        for (auto& bx : {make_box("tkhd", tkhd), make_box("mdia", mdia_b)})
            trak_b.insert(trak_b.end(), bx.begin(), bx.end());
        std::vector<uint8_t> moov_b;
        for (auto& bx : {make_box("mvhd", mvhd), make_box("trak", trak_b)})
            moov_b.insert(moov_b.end(), bx.begin(), bx.end());
        auto moov = make_box("moov", moov_b);
        std::vector<uint8_t> res = ftyp;
        res.insert(res.end(), moov.begin(), moov.end());
        auto mdat = make_box("mdat", {0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44});
        res.insert(res.end(), mdat.begin(), mdat.end());
        return res;
    };
    auto probe_mp4 = build_mp4(0);
    auto real_mp4 = build_mp4(static_cast<uint32_t>(probe_mp4.size() - 8));
    auto d_mp4 = media::open_demuxer(real_mp4.data(), real_mp4.size());
    CHECK(d_mp4 != nullptr && d_mp4->container() == media::ContainerId::Mp4);
    CHECK(d_mp4->streams().size() == 1);
    CHECK(d_mp4->streams()[0].codec == media::CodecId::H264);
    CHECK(d_mp4->streams()[0].width == 640 && d_mp4->streams()[0].height == 360);
    CHECK(d_mp4->streams()[0].extradata.size() == 4);
    media::Packet pk;
    CHECK(d_mp4->read_packet(pk) && pk.keyframe && pk.data.size() == 4 && pk.data[0] == 0xAA);
    CHECK(d_mp4->read_packet(pk) && !pk.keyframe && pk.data.size() == 4 && pk.data[0] == 0x11);
    CHECK(!d_mp4->read_packet(pk));

    // 2. Synthetic WebM / EBML container (Header + Segment(Info, Tracks(V_VP8), Cluster(SimpleBlock)))
    auto ebml_el = [](const std::vector<uint8_t>& id, const std::vector<uint8_t>& body) {
        std::vector<uint8_t> out = id;
        // 1-byte or 2-byte VINT length
        if (body.size() < 126) {
            out.push_back(static_cast<uint8_t>(0x80u | body.size()));
        } else {
            out.push_back(static_cast<uint8_t>(0x40u | ((body.size() >> 8) & 0x3Fu)));
            out.push_back(static_cast<uint8_t>(body.size() & 0xFFu));
        }
        out.insert(out.end(), body.begin(), body.end());
        return out;
    };
    auto ebml_hdr = ebml_el({0x1A, 0x45, 0xDF, 0xA3}, ebml_el({0x42, 0x82}, {'w','e','b','m'}));
    auto info_el = ebml_el({0x15, 0x49, 0xA9, 0x66}, ebml_el({0x2A, 0xD7, 0xB1}, {0x0F, 0x42, 0x40}));
    std::vector<uint8_t> vid_b;
    auto pw = ebml_el({0xB0}, {0x01, 0x40}); // 320
    auto ph = ebml_el({0xBA}, {0x00, 0xF0}); // 240
    vid_b.insert(vid_b.end(), pw.begin(), pw.end());
    vid_b.insert(vid_b.end(), ph.begin(), ph.end());
    std::vector<uint8_t> te_b;
    for (auto& el : {ebml_el({0xD7}, {1}), ebml_el({0x83}, {1}),
                     ebml_el({0x86}, {'V','_','V','P','8'}), ebml_el({0xE0}, vid_b)})
        te_b.insert(te_b.end(), el.begin(), el.end());
    auto tracks_el = ebml_el({0x16, 0x54, 0xAE, 0x6B}, ebml_el({0xAE}, te_b));
    // SimpleBlock: track=1 (0x81), rel_ts=10 (0x00, 0x0A), flags=0x80 (keyframe), payload={0xDE,0xAD}
    std::vector<uint8_t> cl_b;
    auto cts = ebml_el({0xE7}, {0x00, 0x64}); // cluster ts = 100ms
    auto sb = ebml_el({0xA3}, {0x81, 0x00, 0x0A, 0x80, 0xDE, 0xAD});
    cl_b.insert(cl_b.end(), cts.begin(), cts.end());
    cl_b.insert(cl_b.end(), sb.begin(), sb.end());
    auto cluster_el = ebml_el({0x1F, 0x43, 0xB6, 0x75}, cl_b);
    std::vector<uint8_t> seg_b;
    for (auto& el : {info_el, tracks_el, cluster_el}) seg_b.insert(seg_b.end(), el.begin(), el.end());
    auto seg_el = ebml_el({0x18, 0x53, 0x80, 0x67}, seg_b);
    std::vector<uint8_t> webm = ebml_hdr;
    webm.insert(webm.end(), seg_el.begin(), seg_el.end());

    auto d_webm = media::open_demuxer(webm.data(), webm.size());
    CHECK(d_webm != nullptr && d_webm->container() == media::ContainerId::Webm);
    CHECK(d_webm->streams().size() == 1 && d_webm->streams()[0].codec == media::CodecId::Vp8);
    CHECK(d_webm->streams()[0].width == 320 && d_webm->streams()[0].height == 240);
    CHECK(d_webm->read_packet(pk) && pk.keyframe && pk.pts_us == 110000 && pk.data.size() == 2 && pk.data[0] == 0xDE);

    // 3. Synthetic Ogg/Opus demux
    auto make_ogg_page = [&](uint8_t hdr_type, uint64_t gran, uint32_t serial, uint32_t seq, const std::vector<uint8_t>& pkt) {
        std::vector<uint8_t> pg;
        push_str(pg, "OggS");
        pg.push_back(0); pg.push_back(hdr_type);
        push_le64(pg, gran);
        push_le32(pg, serial);
        push_le32(pg, seq);
        push_le32(pg, 0);
        pg.push_back(1);
        pg.push_back(static_cast<uint8_t>(pkt.size()));
        pg.insert(pg.end(), pkt.begin(), pkt.end());
        return pg;
    };
    std::vector<uint8_t> opus_head = {'O','p','u','s','H','e','a','d', 1, 2, 0,0, 0x80,0xBB,0,0, 0,0, 0};
    std::vector<uint8_t> ogg = make_ogg_page(0x02, 0, 42, 0, opus_head);
    auto p2 = make_ogg_page(0x04, 960, 42, 1, {0xFC, 0x01, 0x02});
    ogg.insert(ogg.end(), p2.begin(), p2.end());
    auto d_ogg = media::open_demuxer(ogg.data(), ogg.size());
    CHECK(d_ogg != nullptr && d_ogg->container() == media::ContainerId::Ogg);
    CHECK(d_ogg->streams().size() == 1 && d_ogg->streams()[0].codec == media::CodecId::Opus && d_ogg->streams()[0].channels == 2);
    CHECK(d_ogg->read_packet(pk) && pk.pts_us == 20000 && pk.data.size() == 3 && pk.data[0] == 0xFC);

    // 4. Synthetic IVF (AV1) demux
    std::vector<uint8_t> ivf;
    push_str(ivf, "DKIF");
    push_le16(ivf, 0); push_le16(ivf, 32);
    push_str(ivf, "AV01");
    push_le16(ivf, 1280); push_le16(ivf, 720);
    push_le32(ivf, 60); push_le32(ivf, 1);
    push_le32(ivf, 1); push_le32(ivf, 0);
    push_le32(ivf, 3); push_le64(ivf, 2);
    ivf.push_back(0x12); ivf.push_back(0x00); ivf.push_back(0x0A);
    auto d_ivf = media::open_demuxer(ivf.data(), ivf.size());
    CHECK(d_ivf != nullptr && d_ivf->container() == media::ContainerId::Ivf);
    CHECK(d_ivf->streams()[0].codec == media::CodecId::Av1 && d_ivf->streams()[0].width == 1280);
    CHECK(d_ivf->read_packet(pk) && pk.pts_us == 33333 && pk.data.size() == 3);

    // 5. Raw YUV420p -> RGBA8 VideoDecoder check (white Y=235, U=128, V=128)
    media::StreamInfo vst;
    vst.type = media::MediaType::Video;
    vst.codec = media::CodecId::RawYuv420p;
    vst.width = 4; vst.height = 4;
    auto vdec = media::create_video_decoder(vst);
    CHECK(vdec != nullptr);
    media::Packet vpk;
    vpk.data.assign(16, 235);       // Y = 235 (white)
    vpk.data.insert(vpk.data.end(), 8, 128); // U, V = 128 (neutral)
    media::VideoFrame vf;
    CHECK(vdec->decode(vpk, vf) && vf.valid());
    CHECK(vf.rgba[0] >= 250 && vf.rgba[1] >= 250 && vf.rgba[2] >= 250 && vf.rgba[3] == 255);

    // Chroma can lift one channel above black even when luma is below 16.
    const uint8_t y = 5, u = 148, v = 153;
    for (auto cs : {media::ColorSpace::Bt601, media::ColorSpace::Bt709}) {
        uint8_t pixel[4], row[4];
        media::yuv_pixel_to_rgba(y, u, v, cs, pixel);
        media::yuv420p_to_rgba(&y, 1, &u, 1, &v, 1, 1, 1, cs, row);
        CHECK(std::memcmp(pixel, row, sizeof(pixel)) == 0);
    }
}

void test_postproc_filters() {
    // 1. Spec parser + registry
    media::FilterSpec sp;
    CHECK(media::parse_filter_spec("epx", sp) && sp.kind == media::FilterKind::Epx && sp.active());
    CHECK(media::parse_filter_spec("crt+compute:0.15,0.5,0.25,1.1", sp) &&
          sp.kind == media::FilterKind::Crt && sp.stage == media::FilterStage::Compute &&
          sp.has_params && std::fabs(sp.params[0] - 0.15f) < 1e-4f && std::fabs(sp.params[1] - 0.5f) < 1e-4f);
    CHECK(media::parse_filter_spec("none", sp) && !sp.active());

    // 2. EPX / Scale2x exact corner smoothing on a 3x3 diagonal pattern -> 6x6
    // Pattern:
    //   0 1 0
    //   1 0 0
    //   0 0 0
    // Center pixel (1,1)=black has A=(1,0)=white, C=(0,1)=white, B=(2,1)=black, D=(1,2)=black.
    // Top-left subpixel (2,2) must smooth to white; (3,2), (2,3), (3,3) stay black.
    media::VideoFrame src;
    src.width = 3; src.height = 3; src.format = media::PixelFormat::Rgba8;
    src.rgba.assign(3 * 3 * 4, 0);
    auto set_px = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b) {
        size_t o = (y * src.width + x) * 4;
        src.rgba[o] = r; src.rgba[o + 1] = g; src.rgba[o + 2] = b; src.rgba[o + 3] = 255;
    };
    set_px(1, 0, 255, 255, 255);
    set_px(0, 1, 255, 255, 255);

    media::SwVideoFilter epx;
    CHECK(media::parse_filter_spec("epx", sp) && epx.init(sp));
    media::VideoFrame dst;
    CHECK(epx.apply_frame(src, dst, 6, 6));
    auto px_r = [&](const media::VideoFrame& f, uint32_t x, uint32_t y) { return f.rgba[(y * f.width + x) * 4]; };
    CHECK(px_r(dst, 2, 2) == 255); // smoothed top-left corner
    CHECK(px_r(dst, 3, 2) == 0);   // top-right stays black
    CHECK(px_r(dst, 2, 3) == 0);   // bottom-left stays black
    CHECK(px_r(dst, 3, 3) == 0);   // bottom-right stays black

    // 3. Flat linear-light Trinitron CRT emulation: solid bright gray 16x12 -> 48x36
    media::VideoFrame crt_src;
    crt_src.width = 16; crt_src.height = 12; crt_src.format = media::PixelFormat::Rgba8;
    crt_src.rgba.resize(16 * 12 * 4);
    for (size_t i = 0; i < 16 * 12; ++i) {
        crt_src.rgba[i * 4 + 0] = 200;
        crt_src.rgba[i * 4 + 1] = 200;
        crt_src.rgba[i * 4 + 2] = 200;
        crt_src.rgba[i * 4 + 3] = 255;
    }
    media::SwVideoFilter crt;
    CHECK(media::parse_filter_spec("trinitron", sp) && sp.kind == media::FilterKind::Crt && !sp.full_frame && crt.init(sp));
    media::VideoFrame crt_dst;
    CHECK(crt.apply_frame(crt_src, crt_dst, 48, 36));
    // Flat geometry: corner (0,0) is NOT blacked out by barrel distortion
    CHECK(px_r(crt_dst, 0, 0) > 100);
    // Trinitron vertical RGB aperture-grille stripes: x=24 (R), x=25 (G), x=26 (B)
    const size_t c0 = (19 * 48 + 24) * 4, c1 = (19 * 48 + 25) * 4, c2 = (19 * 48 + 26) * 4;
    CHECK(crt_dst.rgba[c0 + 0] > crt_dst.rgba[c0 + 1]); // R stripe
    CHECK(crt_dst.rgba[c1 + 1] > crt_dst.rgba[c1 + 0]); // G stripe
    CHECK(crt_dst.rgba[c2 + 2] > crt_dst.rgba[c2 + 1]); // B stripe
    // Gaussian scanline profile: center of source row (y=19, f.y=0) brighter than inter-scanline gap (y=18, f.y=-1/3)
    const uint32_t l_edge = crt_dst.rgba[(18 * 48 + 25) * 4 + 1];
    const uint32_t l_mid  = crt_dst.rgba[(19 * 48 + 25) * 4 + 1];
    CHECK(l_mid > l_edge);

    // 4. All new practical built-in filters (sharp, scanlines, slotmask, lcd, cas, bicubic, mono/amber/green)
    for (const char* name : {"sharp", "scanlines", "slotmask", "lcd", "cas", "bicubic", "mono", "amber", "green"}) {
        media::FilterSpec nsp;
        CHECK(media::parse_filter_spec(name, nsp) && nsp.active() && media::filter_is_builtin_shader(nsp.kind));
        media::SwVideoFilter nf;
        CHECK(nf.init(nsp));
        media::VideoFrame ndst;
        CHECK(nf.apply_frame(crt_src, ndst, 48, 36));
        CHECK(ndst.rgba[(19 * 48 + 25) * 4 + 3] == 255);
    }
    // Verify amber phosphor tint (R > G > B) and green phosphor tint (G > R, G > B)
    {
        media::FilterSpec asp, gsp;
        media::SwVideoFilter af, gf;
        media::VideoFrame adst, gdst;
        CHECK(media::parse_filter_spec("amber", asp) && af.init(asp) && af.apply_frame(crt_src, adst, 48, 36));
        CHECK(media::parse_filter_spec("green", gsp) && gf.init(gsp) && gf.apply_frame(crt_src, gdst, 48, 36));
        const size_t mid = (19 * 48 + 24) * 4;
        CHECK(adst.rgba[mid + 0] > adst.rgba[mid + 1] && adst.rgba[mid + 1] > adst.rgba[mid + 2]);
        CHECK(gdst.rgba[mid + 1] > gdst.rgba[mid + 0] && gdst.rgba[mid + 1] > gdst.rgba[mid + 2]);
    }
    // Verify sharp-bilinear preserves solid center pixels cleanly on non-integer 16x12 -> 50x38
    {
        media::FilterSpec ssp;
        media::SwVideoFilter sf;
        media::VideoFrame sdst;
        CHECK(media::parse_filter_spec("sharp-bilinear", ssp) && sf.init(ssp) && sf.apply_frame(crt_src, sdst, 50, 38));
        CHECK(sdst.rgba[(19 * 50 + 25) * 4 + 0] == 200 && sdst.rgba[(19 * 50 + 25) * 4 + 1] == 200);
    }

    // 5. Custom shared callback filter registered in FilterRegistry
    struct InvertCtx { uint32_t calls = 0; } ctx{};
    media::FilterSpec custom{};
    custom.kind = media::FilterKind::Callback;
    custom.callback = [](const media::FilterSurface& d, const media::FilterSurface& s,
                         const media::FilterParams&, void* user) {
        auto* c = static_cast<InvertCtx*>(user);
        ++c->calls;
        for (uint32_t y = 0; y < d.height; ++y) {
            for (uint32_t x = 0; x < d.width; ++x) {
                const uint32_t sx = x * s.width / d.width, sy = y * s.height / d.height;
                const uint8_t* spx = s.data + sy * s.row_bytes() + sx * 4u;
                uint8_t* dpx = d.data + y * d.row_bytes() + x * 4u;
                dpx[0] = static_cast<uint8_t>(255u - spx[0]);
                dpx[1] = static_cast<uint8_t>(255u - spx[1]);
                dpx[2] = static_cast<uint8_t>(255u - spx[2]);
                dpx[3] = 255u;
            }
        }
    };
    custom.callback_user = &ctx;
    media::FilterRegistry::global().register_filter("test-invert", custom);
    media::FilterSpec looked_up;
    CHECK(media::parse_filter_spec("test-invert", looked_up) && looked_up.kind == media::FilterKind::Callback);
    media::SwVideoFilter inv;
    CHECK(inv.init(looked_up));
    media::VideoFrame inv_dst;
    CHECK(inv.apply_frame(src, inv_dst, 6, 6) && ctx.calls == 1u);
    CHECK(px_r(inv_dst, 2, 0) == 0 && px_r(inv_dst, 0, 0) == 255);
    CHECK(media::FilterRegistry::global().unregister_filter("test-invert"));
}

void test_aac_and_opus_decoders() {
    // 1. AAC-LC ADTS + SCE frame decoding (1024-sample frame at 48kHz)
    // Helper bit writer for assembling a spec-conformant ADTS + SCE AAC-LC frame
    struct BitW {
        std::vector<uint8_t> out;
        uint8_t cur = 0; int n = 0;
        void put(uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
            }
        }
        void flush() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
    };
    BitW bw;
    // SCE (id=0), tag=0, global_gain=190 (ISO/IEC 14496-3 normalized [-1,1] PCM range)
    bw.put(0, 3); bw.put(0, 4); bw.put(190, 8);
    // ics_info: reserved=0, win_seq=0 (ONLY_LONG), win_shape=0 (SINE), max_sfb=2, predictor=0
    bw.put(0, 1); bw.put(0, 2); bw.put(0, 1); bw.put(2, 6); bw.put(0, 1);
    // section_data: cb=1 (4-tuple signed, lav=1), sect_len=2 (covers sfb 0..1 = 8 bins)
    bw.put(1, 4); bw.put(2, 5);
    // scale_factor_data: 2 bands, delta=0 each ('0' is 1-bit codeword in sf_huff_table)
    bw.put(0, 1); bw.put(0, 1);
    // pulse=0, tns=0, gain_control=0
    bw.put(0, 1); bw.put(0, 1); bw.put(0, 1);
    // spectral_data: 2 4-tuples from CB1 -> look up symbol for (1,0,0,0) = 1*27 + 1*9 + 1*3 + 1? wait off=1, mod=3:
    // q = (1, 0, 0, 0) -> (2, 1, 1, 1) -> sym = ((2*3+1)*3+1)*3+1 = 67
    const auto& cb1 = media::aac_detail::spectral_huff_table(1);
    auto emit_sym = [&](int16_t sym) {
        for (const auto& e : cb1.entries) {
            if (e.sym == sym) { bw.put(e.code, e.len); return; }
        }
    };
    emit_sym(67); // bin 0..3 = (1, 0, 0, 0)
    emit_sym(40); // bin 4..7 = (0, 0, 0, 0)
    bw.put(7, 3); // ID_END
    bw.flush();

    // Wrap with 7-byte ADTS header (48kHz idx=3, mono ch=1)
    size_t flen = 7 + bw.out.size();
    std::vector<uint8_t> adts(7);
    adts[0] = 0xFF; adts[1] = 0xF1; // MPEG-4, no CRC
    adts[2] = static_cast<uint8_t>((1 << 6) | (3 << 2) | 0); // AAC-LC (profile=1), sr_idx=3 (48k)
    adts[3] = static_cast<uint8_t>((1 << 6) | ((flen >> 11) & 3u));
    adts[4] = static_cast<uint8_t>((flen >> 3) & 0xFFu);
    adts[5] = static_cast<uint8_t>(((flen & 7u) << 5) | 0x1Fu);
    adts[6] = 0xFC;
    adts.insert(adts.end(), bw.out.begin(), bw.out.end());

    media::StreamInfo ast;
    ast.type = media::MediaType::Audio;
    ast.codec = media::CodecId::Aac;
    ast.sample_rate = 48000;
    ast.channels = 1;
    auto adec = media::create_audio_decoder(ast);
    CHECK(adec != nullptr);
    media::Packet apk; apk.data = adts; apk.pts_us = 0;
    media::AudioFrame af;
    CHECK(adec->decode(apk, af) && af.valid() && af.frames == 1024 && af.sample_rate == 48000 && af.channels == 1);
    float peak = 0.0f;
    for (float s : af.samples) peak = std::max(peak, std::fabs(s));
    CHECK(peak > 0.001f); // reconstructed non-zero IMDCT waveform!

    // 2. Opus RFC 6716 decoder (CELT 48kHz fullband 20ms stereo + Ogg OpusHead); tests/host/opus-test has the streams
    media::StreamInfo ost;
    ost.type = media::MediaType::Audio;
    ost.codec = media::CodecId::Opus;
    ost.sample_rate = 48000;
    ost.channels = 2;
    ost.extradata = {'O','p','u','s','H','e','a','d', 1, 2, 0,0, 0x80,0xBB,0,0, 0,0, 0};
    auto odec = media::create_audio_decoder(ost);
    CHECK(odec != nullptr);
    // TOC=0xFC (config 31 = CELT fullband 20ms, stereo=1, code=0 single frame) + payload bytes
    media::Packet opk;
    opk.pts_us = 0;
    opk.data = {0xFC, 0x48, 0xA3, 0x19, 0x7E, 0x55, 0xC2, 0x31, 0x88, 0x44, 0x99, 0x22, 0x11, 0x77, 0x33, 0x66};
    media::AudioFrame oaf;
    CHECK(odec->decode(opk, oaf) && oaf.valid() && oaf.frames == 960 && oaf.sample_rate == 48000 && oaf.channels == 2);
}

void test_h264_video_decoder() {
    // Assemble a spec-conformant Annex-B H.264 Baseline stream:
    //   SPS (16x16), PPS (CAVLC, init_qp=26), IDR I-frame (I_PCM red frame Y=76,U=85,V=255),
    //   and a P-frame with P_Skip referencing the IDR frame!
    struct EgW {
        std::vector<uint8_t> out;
        uint8_t cur = 0; int n = 0;
        void put(uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
            }
        }
        void ue(uint32_t v) {
            uint32_t x = v + 1u;
            int bits = 0;
            for (uint32_t t = x; t > 1; t >>= 1) ++bits;
            put(0, bits);
            put(x, bits + 1);
        }
        void se(int32_t v) { ue(v <= 0 ? static_cast<uint32_t>(-2 * v) : static_cast<uint32_t>(2 * v - 1)); }
        void align() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
        std::vector<uint8_t> rbsp_stop() { put(1, 1); align(); return out; }
    };

    auto annexb_nal = [](uint8_t hdr, const std::vector<uint8_t>& rbsp) {
        std::vector<uint8_t> v = {0, 0, 0, 1, hdr};
        int zeros = 0;
        for (uint8_t b : rbsp) {
            if (zeros == 2 && b <= 3) { v.push_back(3); zeros = 0; }
            v.push_back(b);
            zeros = (b == 0) ? (zeros + 1) : 0;
        }
        return v;
    };

    // SPS: Baseline profile_idc=66, level=30, 1x1 macroblock (16x16), frame_mbs_only=1
    EgW sps;
    sps.put(66, 8); sps.put(0xC0, 8); sps.put(30, 8);
    sps.ue(0); // sps_id
    sps.ue(0); // log2_max_frame_num_minus4
    sps.ue(0); // poc_type=0
    sps.ue(0); // log2_max_poc_lsb_minus4
    sps.ue(1); // max_num_ref_frames
    sps.put(0, 1); // gaps
    sps.ue(0); // mb_w - 1 = 0 -> 16px
    sps.ue(0); // mb_h - 1 = 0 -> 16px
    sps.put(1, 1); // frame_mbs_only
    sps.put(1, 1); // direct_8x8
    sps.put(0, 1); // no crop
    sps.put(0, 1); // no VUI
    auto sps_nal = annexb_nal(0x67, sps.rbsp_stop());

    // PPS: CAVLC, init_qp=26
    EgW pps;
    pps.ue(0); pps.ue(0); pps.put(0, 1); pps.put(0, 1);
    pps.ue(0); pps.ue(0); pps.ue(0); pps.put(0, 1); pps.put(0, 2);
    pps.se(0); pps.se(0); pps.se(0); pps.put(0, 1); pps.put(0, 1); pps.put(0, 1);
    auto pps_nal = annexb_nal(0x68, pps.rbsp_stop());

    // IDR I-slice with I_PCM macroblock (Y=81, U=90, V=240 -> vivid red!)
    EgW idr;
    idr.ue(0); // first_mb
    idr.ue(2); // I-slice
    idr.ue(0); // pps_id
    idr.put(0, 4); // frame_num
    idr.ue(0); // idr_pic_id
    idr.put(0, 4); // poc_lsb
    idr.put(0, 1); idr.put(0, 1); // dec_ref_pic_marking
    idr.se(0); // slice_qp_delta
    idr.ue(25); // I_PCM!
    idr.align();
    for (int i = 0; i < 256; ++i) idr.put(81, 8);
    for (int i = 0; i < 64; ++i)  idr.put(90, 8);
    for (int i = 0; i < 64; ++i)  idr.put(240, 8);
    auto idr_nal = annexb_nal(0x65, idr.rbsp_stop());

    // P-slice with P_Skip=1 (copies reference IDR frame via MC!)
    EgW psl;
    psl.ue(0); // first_mb
    psl.ue(0); // P-slice
    psl.ue(0); // pps_id
    psl.put(1, 4); // frame_num
    psl.put(2, 4); // poc_lsb
    psl.put(0, 1); // num_ref_idx_override=0
    psl.put(0, 1); // ref_pic_list_mod=0
    psl.put(0, 1); // dec_ref_pic_marking=0
    psl.se(0); // slice_qp_delta
    psl.ue(1); // mb_skip_run = 1!
    auto p_nal = annexb_nal(0x41, psl.rbsp_stop());

    media::StreamInfo vst;
    vst.type = media::MediaType::Video;
    vst.codec = media::CodecId::H264;
    auto dec = media::create_video_decoder(vst);
    CHECK(dec != nullptr);

    media::Packet pk1;
    pk1.data.insert(pk1.data.end(), sps_nal.begin(), sps_nal.end());
    pk1.data.insert(pk1.data.end(), pps_nal.begin(), pps_nal.end());
    pk1.data.insert(pk1.data.end(), idr_nal.begin(), idr_nal.end());
    media::VideoFrame f1;
    CHECK(dec->decode(pk1, f1) && f1.valid() && f1.width == 16 && f1.height == 16);
    CHECK(f1.rgba[0] >= 220 && f1.rgba[1] <= 30 && f1.rgba[2] <= 30 && f1.rgba[3] == 255); // Vivid red!
    CHECK(f1.rgba[1] <= 4); // small and without a named matrix: BT.601, BT.709 would give 24

    media::Packet pk2; pk2.data = p_nal; pk2.pts_us = 33333;
    media::VideoFrame f2;
    CHECK(dec->decode(pk2, f2) && f2.valid() && f2.width == 16 && f2.height == 16);
    CHECK(f2.rgba == f1.rgba); // P-frame MC matches reference frame!
}

void test_video_queue() {
    using Result = media::VideoQueue::Result;
    media::VideoQueue queue;
    auto run = [&](int depth, int prefill, int total, Result end, int reject = -1) {
        int slots[5] = {};
        int produced = 0, shown = 0;
        bool ordered = true;
        const bool ok = queue.play(depth, prefill, [&](int i) {
            if (produced == total) return end;
            slots[i] = ++produced;
            return Result::Frame;
        }, [&](int i) {
            if (shown == reject) return false;
            ++shown;
            if (slots[i] != shown) ordered = false;
            return true;
        });
        CHECK(ok == (reject < 0 && end == Result::End));
        CHECK(ordered && shown == (reject < 0 ? total : reject));
        CHECK(produced >= shown && produced <= shown + depth);
    };
    run(1, 1, 8, Result::End);
    run(2, 1, 257, Result::End);
    run(5, 5, 0, Result::End);
    run(5, 5, 2, Result::End);
    run(5, 5, 3, Result::Error);
    run(5, 5, 1024, Result::End, 0);
    run(5, 5, 1024, Result::End, 37);
    run(5, 5, 1024, Result::End);
}

void test_vp9_and_av1_video_decoders() {
    struct BitW {
        std::vector<uint8_t> out;
        uint8_t cur = 0; int n = 0;
        void put(uint32_t v, int bits) {
            for (int i = bits - 1; i >= 0; --i) {
                cur = static_cast<uint8_t>((cur << 1) | ((v >> i) & 1u));
                if (++n == 8) { out.push_back(cur); cur = 0; n = 0; }
            }
        }
        void align() { if (n) { out.push_back(static_cast<uint8_t>(cur << (8 - n))); cur = 0; n = 0; } }
    };

    // 1. VP9: a frame that is not valid, then real ones
    BitW vp9;
    vp9.put(2, 2); // frame_marker=2
    vp9.put(0, 1); vp9.put(0, 1); // profile=0
    vp9.put(0, 1); // show_existing_frame=0
    vp9.put(0, 1); // frame_type=0 (KEY_FRAME)
    vp9.put(1, 1); // show_frame=1
    vp9.put(1, 1); // error_resilient=1
    vp9.put(0x49, 8); vp9.put(0x83, 8); vp9.put(0x42, 8); // VP9 sync code
    vp9.put(2, 3); vp9.put(0, 1); // BT.709 studio
    vp9.put(15, 16); vp9.put(15, 16); // 16x16
    vp9.put(0, 1); // render_size_diff=0
    vp9.put(0, 2); // frame_context_idx=0
    vp9.put(0, 6); vp9.put(0, 3); vp9.put(0, 1); // loop filter
    vp9.put(40, 8); vp9.put(0, 1); vp9.put(0, 1); vp9.put(0, 1); // base_q=40
    vp9.put(0, 1); // segmentation=0
    vp9.put(0, 1); // tile_rows_log2=0
    vp9.put(0, 16); // compressed header_size=0
    vp9.align();
    // Tile bytes for boolean coder
    vp9.out.push_back(0x80); vp9.out.push_back(0x40); vp9.out.push_back(0x00); vp9.out.push_back(0x00);

    media::StreamInfo vp9st;
    vp9st.type = media::MediaType::Video; vp9st.codec = media::CodecId::Vp9;
    auto vp9dec = media::create_video_decoder(vp9st);
    CHECK(vp9dec != nullptr);
    media::Packet vp9pk; vp9pk.data = vp9.out;
    media::VideoFrame vp9f;
    CHECK(!vp9dec->decode(vp9pk, vp9f)); // a compressed header of size 0 is not valid

    // Made by libvpx: a red key frame, an inter frame that turns blue, a red key frame of 4:4:4 GBR
    static constexpr uint8_t kRed[] = {
        0x82, 0x49, 0x83, 0x42, 0x00, 0x00, 0xf0, 0x00, 0xf6, 0x00, 0x38, 0x24, 0x1c, 0x18, 0x1e, 0x00, 0x00, 0x30, 0x60, 0x00, 0x00,
        0x10, 0xbf, 0xff, 0xfc, 0x39, 0x88, 0xff, 0xff, 0xff, 0xff, 0x30, 0xd5, 0xff, 0xff, 0xff, 0xff, 0xa8, 0xec, 0x00, 0x00};
    static constexpr uint8_t kBlue[] = {
        0x86, 0x00, 0x40, 0x92, 0xf0, 0x01, 0x28, 0x00, 0x00, 0x0c, 0x60, 0x00, 0x00, 0x01, 0x12, 0xff, 0xff, 0xd9, 0x10, 0x3f, 0xff,
        0xff, 0xff, 0xb4, 0x5c, 0xff, 0xff, 0xd9, 0xd0, 0x00};
    static constexpr uint8_t kGbr[] = {
        0xa2, 0x49, 0x83, 0x42, 0xe0, 0x00, 0xf0, 0x00, 0xf6, 0x00, 0x38, 0x24, 0x1c, 0x18, 0x0a, 0x00, 0x00, 0x30, 0x60, 0x00, 0x00, 0x10,
        0xbf, 0xff, 0xff, 0x3b, 0x82, 0x91, 0xff, 0xff, 0xff, 0xff, 0xe7, 0x70, 0x52, 0x3f, 0xff, 0xff, 0xff, 0xfc, 0xed, 0x6f, 0x40, 0x00};
    const auto vp9_all = [&](const media::VideoFrame& f, bool red) {
        if (!f.valid() || f.width != 16 || f.height != 16) return false;
        for (size_t i = 0; i < f.rgba.size(); i += 4)
            if (f.rgba[i + (red ? 0 : 2)] < 220 || f.rgba[i + (red ? 2 : 0)] > 30 || f.rgba[i + 1] > 30 || f.rgba[i + 3] != 255) return false;
        return true;
    };
    vp9pk.data.assign(kBlue, kBlue + sizeof(kBlue));
    CHECK(!vp9dec->decode(vp9pk, vp9f)); // no reference frame yet
    vp9pk.data.assign(kRed, kRed + sizeof(kRed));
    CHECK(vp9dec->decode(vp9pk, vp9f) && vp9_all(vp9f, true));

    // show_existing_frame repeats the red frame out of slot 0
    BitW vp9show;
    vp9show.put(2, 2); vp9show.put(0, 2); vp9show.put(1, 1); vp9show.put(0, 3); vp9show.align();
    media::Packet vp9pk2; vp9pk2.data = vp9show.out;
    media::VideoFrame vp9f2;
    CHECK(vp9dec->decode(vp9pk2, vp9f2) && vp9f2.valid() && vp9f2.rgba == vp9f.rgba);
    vp9pk.data.assign(kBlue, kBlue + sizeof(kBlue));
    CHECK(vp9dec->decode(vp9pk, vp9f) && vp9_all(vp9f, false));
    vp9pk.data.assign(kGbr, kGbr + sizeof(kGbr));
    CHECK(vp9dec->decode(vp9pk, vp9f) && vp9_all(vp9f, true));

    // 2. AV1 still picture of 16x16 samples, red above blue (ffmpeg color sources, aomenc --profile=1 --cq-level=10)
    static constexpr uint8_t kStill[] = {
        0x12, 0x00, 0x0a, 0x08, 0x38, 0x0c, 0xff, 0xdb, 0x41, 0x81, 0x81, 0x84, 0x32, 0x16, 0x44, 0xa0, 0x00, 0x00,
        0x10, 0x00, 0x00, 0x10, 0xa7, 0xc2, 0xee, 0x56, 0xb4, 0x6b, 0x86, 0xdb, 0xa7, 0x4a, 0x81, 0x16, 0xfb, 0x40,
    };
    media::StreamInfo av1st;
    av1st.type = media::MediaType::Video; av1st.codec = media::CodecId::Av1;
    auto av1dec = media::create_video_decoder(av1st);
    CHECK(av1dec != nullptr);
    media::Packet av1pk; av1pk.data.assign(kStill, kStill + sizeof(kStill));
    media::VideoFrame av1f;
    CHECK(av1dec->decode(av1pk, av1f) && av1f.valid() && av1f.width == 16 && av1f.height == 16);
    bool av1_ok = true;
    for (size_t i = 0; i < av1f.rgba.size(); i += 4) {
        const uint8_t* px = &av1f.rgba[i];
        const bool red = i < av1f.rgba.size() / 2;
        av1_ok = av1_ok && px[red ? 0 : 2] >= 253 && px[1] <= 1 && px[red ? 2 : 0] <= 1 && px[3] == 255;
    }
    CHECK(av1_ok);

    // A display may supply non-contiguous rows. Reverse them and guard
    // the gaps to catch both channel order and row addressing errors.
    {
        auto native = std::make_unique<media::Av1VideoDecoder>();
        CHECK(native->open(av1st));
        const media::Av1VideoDecoder::Picture* picture = nullptr;
        media::Packet delimiter;
        delimiter.data = {0x12, 0};
        CHECK(native->decode_native(delimiter, picture) && !picture);
        CHECK(native->decode_native(av1pk, picture));
        CHECK(picture && picture->width == 16 && picture->height == 16);
        if (picture && picture->width == 16 && picture->height == 16) {
            uint8_t storage[16][69], *rows[16];
            std::memset(storage, 0xac, sizeof(storage));
            for (int y = 0; y < 16; ++y) rows[y] = storage[15 - y];
            native->convert_bgra(*picture, rows);
            bool ok = true;
            for (int y = 0; y < 16; ++y) {
                for (int i = 0; i < 64; ++i)
                    ok &= rows[y][i] == av1f.rgba[64 * y + ((i & 1) ? i : i ^ 2)];
                for (int i = 64; i < 69; ++i) ok &= rows[y][i] == 0xac;
            }
            CHECK(ok);
        }
        media::Packet damaged = av1pk;
        damaged.data.push_back(0x80); // forbidden bit after a complete picture
        CHECK(!native->decode_native(damaged, picture) && !picture);
    }
    for (size_t n = 0; n < 24; ++n) { // without the sequence header, or a part of the frame header
        auto cut = media::create_video_decoder(av1st);
        av1pk.data.assign(kStill, kStill + n);
        CHECK(!cut->decode(av1pk, av1f));
    }

    // 7. Indeo 4 (IV41) keyframe + transparency mask via create_video_decoder(CodecId::Indeo4)
    {
        media::StreamInfo iv4st;
        iv4st.type = media::MediaType::Video;
        iv4st.codec = media::CodecId::Indeo4;
        iv4st.width = 16;
        iv4st.height = 16;
        auto iv4dec = media::create_video_decoder(iv4st);
        CHECK(iv4dec != nullptr);
        std::vector<uint8_t> iv4_bytes{248,255,35,14,1,0,1,128,7,0,0,
                                       0,0,0,0,0,14,0,0, 1,16,64,213,3,14,0,0, 2,16,64,213,3,14,0,0};
        iv4_bytes.resize(35 + 14, 0);
        iv4_bytes[35] = 0x23;
        iv4_bytes[47] = 0x80;
        iv4_bytes[48] = 0x40;
        iv4_bytes.insert(iv4_bytes.end(), {30,0,32,32,0,30,1});
        iv4_bytes.resize(iv4_bytes.size() + 10, 0);
        media::Packet iv4pk;
        iv4pk.data = iv4_bytes;
        media::VideoFrame iv4f;
        CHECK(iv4dec->decode(iv4pk, iv4f) && iv4f.valid() && iv4f.width == 16 && iv4f.height == 16);
        bool iv4_ok = true;
        for (size_t i = 0; i < 256; ++i) {
            const uint8_t* p = &iv4f.rgba[i * 4];
            const uint8_t exp_a = (i >= 8 && i < 16) ? 255 : 0;
            iv4_ok = iv4_ok && p[0] == 0x82 && p[1] == 0x82 && p[2] == 0x82 && p[3] == exp_a;
        }
        CHECK(iv4_ok);
        // Truncated packets must fail cleanly without crashing
        for (size_t n = 0; n < 35; ++n) {
            auto cut = media::create_video_decoder(iv4st);
            media::Packet bad;
            bad.data.assign(iv4_bytes.begin(), iv4_bytes.begin() + n);
            CHECK(!cut->decode(bad, iv4f));
        }
    }
}

void test_capture_encode_mux_rtmp_webrtc() {
    // 1. Generic Capture Subsystem (device enumeration, synthetic camera & mic, RGBA->YUV420p)
    auto devs = media::enumerate_capture_devices();
    CHECK(!devs.empty());

    media::SyntheticVideoCapture vcap;
    media::VideoCaptureConfig vcfg;
    vcfg.width = 64; vcfg.height = 48; vcfg.fps = 30;
    CHECK(vcap.open(vcfg) && vcap.is_open());
    media::VideoFrame cap_vf;
    CHECK(vcap.capture_frame(cap_vf) && cap_vf.valid() && cap_vf.width == 64 && cap_vf.height == 48);

    media::SyntheticAudioCapture acap;
    media::AudioCaptureConfig acfg;
    acfg.sample_rate = 48000; acfg.channels = 2; acfg.frame_samples = 1024;
    CHECK(acap.open(acfg) && acap.is_open());
    media::AudioFrame cap_af;
    CHECK(acap.capture_frame(cap_af) && cap_af.valid() && cap_af.frames == 1024 && cap_af.channels == 2);

    // 2. Real-Time H.264, AAC-LC & Opus Encoders -> Decoders Round-Trip!
    media::H264VideoEncoder h264_enc;
    media::VideoEncoderConfig ecfg;
    ecfg.width = 64; ecfg.height = 48; ecfg.fps = 30; ecfg.qp = 24; ecfg.keyframe_interval = 30;
    CHECK(h264_enc.open(ecfg) && !h264_enc.extradata().empty());
    media::Packet h264_pkt;
    CHECK(h264_enc.encode_rgba(cap_vf.rgba.data(), cap_vf.width * 4u, 0, h264_pkt, true, media::H264Format::Avcc));
    CHECK(h264_pkt.keyframe && !h264_pkt.data.empty());

    media::StreamInfo h264_st;
    h264_st.type = media::MediaType::Video;
    h264_st.codec = media::CodecId::H264;
    h264_st.width = 64; h264_st.height = 48;
    h264_st.extradata = h264_enc.extradata();
    auto h264_dec = media::create_video_decoder(h264_st);
    media::VideoFrame dec_vf;
    CHECK(h264_dec && h264_dec->decode(h264_pkt, dec_vf) && dec_vf.valid() && dec_vf.width == 64 && dec_vf.height == 48);

    // The stream names BT.709, so that small pictures keep their colors, too
    std::vector<uint8_t> green;
    for (int i = 0; i < 64 * 48; ++i) green.insert(green.end(), {0, 200, 0, 255});
    media::VideoFrame green_vf;
    CHECK(h264_enc.encode_rgba(green.data(), 64 * 4u, 33333, h264_pkt, true, media::H264Format::Avcc));
    CHECK(h264_dec->decode(h264_pkt, green_vf) && green_vf.valid());
    const uint8_t* px = green_vf.rgba.data() + (24 * 64 + 32) * 4;
    CHECK(px[0] <= 6 && px[1] >= 194 && px[1] <= 206 && px[2] <= 6);

    media::AacAudioEncoder aac_enc;
    media::AudioEncoderConfig aecfg;
    aecfg.sample_rate = 48000; aecfg.channels = 2; aecfg.bitrate_kbps = 128;
    CHECK(aac_enc.open(aecfg) && aac_enc.extradata().size() >= 2);
    media::Packet aac_pkt;
    CHECK(aac_enc.encode(cap_af.samples.data(), cap_af.frames, 0, aac_pkt, false));
    CHECK(!aac_pkt.data.empty());

    media::StreamInfo aac_st;
    aac_st.type = media::MediaType::Audio;
    aac_st.codec = media::CodecId::Aac;
    aac_st.sample_rate = 48000; aac_st.channels = 2;
    aac_st.extradata = aac_enc.extradata();
    auto aac_dec = media::create_audio_decoder(aac_st);
    media::AudioFrame dec_af;
    CHECK(aac_dec && aac_dec->decode(aac_pkt, dec_af) && dec_af.valid() && dec_af.frames == 1024 && dec_af.channels == 2);

    media::OpusAudioEncoder opus_enc;
    CHECK(opus_enc.open(aecfg) && opus_enc.extradata().size() >= 19);
    media::Packet opus_pkt;
    CHECK(opus_enc.encode(cap_af.samples.data(), 960, 0, opus_pkt) && !opus_pkt.data.empty());
    media::StreamInfo opus_st;
    opus_st.type = media::MediaType::Audio; opus_st.codec = media::CodecId::Opus;
    opus_st.sample_rate = 48000; opus_st.channels = 2;
    opus_st.extradata = opus_enc.extradata();
    auto opus_dec = media::create_audio_decoder(opus_st);
    media::AudioFrame dec_oaf;
    CHECK(opus_dec && opus_dec->decode(opus_pkt, dec_oaf) && dec_oaf.valid() && dec_oaf.frames > 0 && dec_oaf.frames <= 960);
    media::Packet opus_pkt2;
    CHECK(opus_enc.encode(cap_af.samples.data(), 960, 20000, opus_pkt2) && !opus_pkt2.data.empty());
    CHECK(opus_dec->decode(opus_pkt2, dec_oaf) && dec_oaf.valid() && dec_oaf.frames == 960);

    // 3. Fragmented MP4 Muxer -> Mp4Demuxer Round-Trip (verifying avcC + esds AudioSpecificConfig unwrap!)
    media::Mp4Muxer mp4_mux;
    uint32_t vtid = mp4_mux.add_video_track(media::CodecId::H264, 64, 48, 30, h264_enc.extradata());
    uint32_t atid = mp4_mux.add_audio_track(media::CodecId::Aac, 48000, 2, aac_enc.extradata());
    auto fmp4 = mp4_mux.build_init_segment();
    CHECK(mp4_mux.add_sample(vtid, h264_pkt.data.data(), h264_pkt.data.size(), 0, 0, 33333, true));
    CHECK(mp4_mux.add_sample(atid, aac_pkt.data.data(), aac_pkt.data.size(), 0, 0, 21333, true));
    auto frag = mp4_mux.flush_fragment();
    fmp4.insert(fmp4.end(), frag.begin(), frag.end());

    media::MediaPipeline fmp4_pipe;
    CHECK(fmp4_pipe.open(fmp4.data(), fmp4.size()));
    CHECK(fmp4_pipe.video_stream() && fmp4_pipe.video_stream()->codec == media::CodecId::H264);
    CHECK(fmp4_pipe.audio_stream() && fmp4_pipe.audio_stream()->codec == media::CodecId::Aac);
    CHECK(fmp4_pipe.audio_stream()->extradata.size() >= 2 && fmp4_pipe.audio_stream()->extradata == aac_enc.extradata());

    // 4. End-to-End RTMP 1.0 Live Streaming Publisher <-> Loopback Ingest Server (YouTube/Twitch path!)
    int fds[2] = {-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    if (fds[0] >= 0 && fds[1] >= 0) {
        media::PosixTcpRtmpTransport cli_tr(fds[0]), srv_tr(fds[1]);
        media::RtmpLoopbackServer srv;
        std::thread srv_thr([&]() { (void)srv.serve(srv_tr); });

        media::RtmpPublisher pub;
        bool pub_ok = pub.connect(cli_tr, "rtmp://live.twitch.tv/app/live_test_key_12345");
        CHECK(pub_ok);
        CHECK(pub.send_metadata(64, 48, 30.0, 1500.0, 128.0, 48000, 2));
        CHECK(pub.send_avc_config(h264_enc.extradata().data(), h264_enc.extradata().size()));
        CHECK(pub.send_aac_config(aac_enc.extradata().data(), aac_enc.extradata().size()));
        CHECK(pub.send_video_frame(h264_pkt.data.data(), h264_pkt.data.size(), 0, 0, true));
        CHECK(pub.send_audio_frame(aac_pkt.data.data(), aac_pkt.data.size(), 0));
        pub.close();
        cli_tr.close();
        srv_thr.join();

        CHECK(srv.handshake_ok());
        CHECK(srv.app() == "app" && srv.stream_key() == "live_test_key_12345");
        CHECK(srv.has_metadata() && srv.avc_config() == h264_enc.extradata() && srv.aac_config() == aac_enc.extradata());
        CHECK(srv.frames().size() == 2);
    }

    // 5. WebRTC Transport Stack (STUN + SDP JSEP + H.264 FU-A RTP + RFC 3711 SRTP)
    std::array<uint8_t, 12> tid = {1,2,3,4,5,6,7,8,9,10,11,12};
    auto stun_req = media::rtc::build_binding_request(tid, "ufragA:ufragB", "secretpass", 123456, true);
    media::rtc::StunMessage parsed_stun;
    CHECK(media::rtc::parse_stun(stun_req, parsed_stun));
    CHECK(media::rtc::verify_stun_fingerprint(stun_req.data(), stun_req.size()));
    CHECK(media::rtc::verify_stun_integrity(stun_req.data(), stun_req.size(), "secretpass"));

    auto offer = media::rtc::create_offer(true, true, true);
    std::string offer_sdp = media::rtc::format_sdp(offer);
    auto offer2 = media::rtc::parse_sdp(offer_sdp);
    auto answer = media::rtc::create_answer(offer2);
    CHECK(offer2.media.size() == 3 && answer.media.size() == 3);

    uint8_t mkey[16] = {0xE1,0xF9,0x7A,0x0D,0x3E,0x01,0x8B,0xE0,0xD6,0x4F,0xA3,0x2C,0x06,0xDE,0x41,0x39};
    uint8_t msalt[14] = {0x0E,0xC6,0x75,0xAD,0x49,0x8A,0xFE,0xEB,0xB6,0x96,0x0B,0x3A,0xAB,0xE6};
    media::rtc::SrtpSession srtp_tx, srtp_rx;
    CHECK(srtp_tx.init(mkey, msalt) && srtp_rx.init(mkey, msalt));

    media::Packet h264_annexb;
    CHECK(h264_enc.encode_rgba(cap_vf.rgba.data(), cap_vf.width * 4u, 33333, h264_annexb, true, media::H264Format::AnnexB));
    media::rtc::H264RtpPacketizer h264_pktz(0xCAFEBABEu, 102, 200); // Force FU-A fragmentation!
    media::rtc::H264RtpDepacketizer h264_depktz;
    std::vector<media::rtc::RtpPacket> rtp_pkts;
    h264_pktz.packetize_annexb(h264_annexb.data.data(), h264_annexb.data.size(), 3000, rtp_pkts);
    CHECK(!rtp_pkts.empty());
    std::vector<uint8_t> reassembled_au;
    bool got_au = false;
    for (const auto& rp : rtp_pkts) {
        std::vector<uint8_t> raw_rtp, srtp_buf, dec_rtp;
        CHECK(rp.serialize(raw_rtp));
        CHECK(srtp_tx.protect_rtp(raw_rtp.data(), raw_rtp.size(), srtp_buf));
        CHECK(srtp_rx.unprotect_rtp(srtp_buf.data(), srtp_buf.size(), dec_rtp));
        CHECK(dec_rtp == raw_rtp);
        media::rtc::RtpPacket drp;
        CHECK(media::rtc::RtpPacket::parse(dec_rtp.data(), dec_rtp.size(), drp));
        if (h264_depktz.push(drp, reassembled_au)) got_au = true;
    }
    CHECK(got_au && !reassembled_au.empty());
}

void test_pcm_silence() {
    uint8_t u8[3] = {1, 2, 3};
    snd::pcm_fill_silence(u8, sizeof(u8), 8);
    CHECK(u8[0] == 0x80 && u8[1] == 0x80 && u8[2] == 0x80);
    uint8_t s16[4] = {1, 2, 3, 4};
    snd::pcm_fill_silence(s16, sizeof(s16), 16);
    CHECK(s16[0] == 0 && s16[1] == 0 && s16[2] == 0 && s16[3] == 0);
}

void test_yuy2_layout() {
    uint32_t stride = 0;
    CHECK(media::yuy2_layout(2, 1, 0, 4, stride) && stride == 4);
    CHECK(media::yuy2_layout(3, 1, 0, 8, stride) && stride == 8);
    CHECK(!media::yuy2_layout(3, 1, 0, 6, stride));
    CHECK(!media::yuy2_layout(3, 2, 8, 12, stride));
    CHECK(media::yuy2_layout(3, 2, 10, 20, stride) && stride == 10);
    CHECK(!media::yuy2_layout(UINT32_MAX, 1, 0, SIZE_MAX, stride));
}

void test_audio_codec_mux() {
    auto& mux = media::AudioCodecMux::instance();
    const KrnlAudioCodecOps* ops = krnl_audio_codec_ops();
    CHECK(ops != nullptr && ops->abi_version == kKrnlAudioCodecAbiVersion);

    // 1. Verify codec list reports built-in containers, codecs, and synth backends
    char list_buf[1024]{};
    CHECK(ops->list_codecs(list_buf, sizeof(list_buf)) > 0);
    CHECK(std::strstr(list_buf, "wav") != nullptr);
    CHECK(std::strstr(list_buf, "aiff") != nullptr);
    CHECK(std::strstr(list_buf, "au") != nullptr);
    CHECK(std::strstr(list_buf, "flac") != nullptr);
    CHECK(std::strstr(list_buf, "adts") != nullptr);
    CHECK(std::strstr(list_buf, "midi") != nullptr);
    CHECK(std::strstr(list_buf, "opus") != nullptr);

    // 2. AIFF (16-bit big-endian stereo PCM at 44100 Hz)
    {
        std::vector<uint8_t> aiff;
        auto push_str = [&](const char* s) { aiff.insert(aiff.end(), s, s + 4); };
        auto push_be16 = [&](uint16_t x) { uint8_t b[2]; abi::wr_be16(b, x); aiff.insert(aiff.end(), b, b + 2); };
        constexpr uint32_t kFrames = 128;
        const uint32_t ssnd_payload = 8 + kFrames * 4;
        const uint32_t form_sz = 4 + (8 + 18) + (8 + ssnd_payload);
        push_str("FORM"); push_be32(aiff, form_sz); push_str("AIFF");
        push_str("COMM"); push_be32(aiff, 18);
        push_be16(2);              // channels
        push_be32(aiff, kFrames);  // frames
        push_be16(16);             // sample size
        // 80-bit IEEE 754 extended for 44100.0: exp=0x400E (16383+15), mantissa=44100<<48 = 0xAC44000000000000
        push_be16(0x400Eu);
        push_be32(aiff, 0xAC440000u);
        push_be32(aiff, 0x00000000u);
        push_str("SSND"); push_be32(aiff, ssnd_payload);
        push_be32(aiff, 0); push_be32(aiff, 0);
        for (uint32_t i = 0; i < kFrames; ++i) {
            const int16_t v = (i & 1) ? 12000 : -12000;
            push_be16(static_cast<uint16_t>(v));
            push_be16(static_cast<uint16_t>(-v));
        }

        CHECK(media::detect_container(aiff.data(), aiff.size()) == media::ContainerId::Aiff);
        KrnlAudioInfo info{};
        void* s = ops->open_mem(aiff.data(), aiff.size(), "aiff", nullptr, &info);
        CHECK(s != nullptr);
        if (s) {
            CHECK(std::strcmp(info.container, "aiff") == 0);
            CHECK(std::strcmp(info.codec, "pcm_s16be") == 0);
            CHECK(info.sample_rate == 44100 && info.channels == 2);
            int16_t out[kFrames * 2]{};
            CHECK(ops->read_s16le(s, out, kFrames, 44100, 2) == kFrames);
            CHECK(out[0] < -11900 && out[1] > 11900 && out[2] > 11900 && out[3] < -11900);
            CHECK(ops->read_s16le(s, out, kFrames, 44100, 2) == 0);
            ops->close(s);
        }
    }

    // 3. Sun/NeXT AU (16-bit big-endian mono PCM at 22050 Hz -> resampled streaming to 48000 Hz stereo)
    {
        std::vector<uint8_t> au;
        constexpr uint32_t kFrames = 2205; // 100 ms at 22050 Hz
        au.insert(au.end(), {'.', 's', 'n', 'd'});
        push_be32(au, 24);
        push_be32(au, kFrames * 2);
        push_be32(au, 3); // 16-bit BE linear PCM
        push_be32(au, 22050);
        push_be32(au, 1);
        for (uint32_t i = 0; i < kFrames; ++i) {
            const int16_t v = static_cast<int16_t>(10000.0 * std::sin(2.0 * 3.14159265358979 * 440.0 * i / 22050.0));
            uint8_t b[2]; abi::wr_be16(b, static_cast<uint16_t>(v));
            au.insert(au.end(), b, b + 2);
        }

        CHECK(media::detect_container(au.data(), au.size()) == media::ContainerId::Au);
        auto s = mux.open_memory(au.data(), au.size(), "au");
        CHECK(s != nullptr);
        if (s) {
            CHECK(std::strcmp(s->info().container, "au") == 0);
            CHECK(s->info().sample_rate == 22050 && s->info().channels == 1);
            size_t total_out = 0;
            int16_t chunk[256 * 2];
            while (size_t got = s->read_s16le(chunk, 256, 48000, 2)) {
                total_out += got;
                // Mono->stereo upmix must produce identical L/R channels
                CHECK(chunk[0] == chunk[1]);
            }
            // Expect ~4800 frames (100 ms at 48 kHz)
            CHECK(total_out >= 4750 && total_out <= 4850);
        }
    }

    // 4. Raw ADTS AAC stream (encoded by AacAudioEncoder with ADTS header -> mux open_memory)
    {
        media::AacAudioEncoder aac_enc;
        media::AudioEncoderConfig aecfg;
        aecfg.sample_rate = 48000; aecfg.channels = 2; aecfg.bitrate_kbps = 128;
        CHECK(aac_enc.open(aecfg));
        std::vector<float> pcm(1024 * 2, 0.25f);
        media::Packet p1, p2;
        CHECK(aac_enc.encode(pcm.data(), 1024, 0, p1, true));
        CHECK(aac_enc.encode(pcm.data(), 1024, 21333, p2, true));
        std::vector<uint8_t> adts = p1.data;
        adts.insert(adts.end(), p2.data.begin(), p2.data.end());

        CHECK(media::detect_container(adts.data(), adts.size()) == media::ContainerId::Adts);
        auto s = mux.open_memory(adts.data(), adts.size(), "aac");
        CHECK(s != nullptr);
        if (s) {
            CHECK(std::strcmp(s->info().container, "adts") == 0);
            CHECK(std::strcmp(s->info().codec, "aac") == 0);
            CHECK(s->info().sample_rate == 48000 && s->info().channels == 2);
            int16_t out[1024 * 2];
            size_t total = 0;
            while (size_t got = s->read_s16le(out, 512, 48000, 2)) total += got;
            CHECK(total == 2048);
        }
    }

    // 5. Standard MIDI File (.mid) synthesized through AudioCodecMux via libsndsynth
    {
        std::vector<uint8_t> mid;
        // MThd: format 0, 1 track, 480 ticks/quarter
        mid.insert(mid.end(), {'M','T','h','d', 0,0,0,6, 0,0, 0,1, 0x01,0xE0});
        // MTrk: note on C4 (60) vel 100, delta 120 ticks, note off C4, end of track
        const uint8_t trk[] = {
            0x00, 0x90, 60, 100,
            0x78, 0x80, 60, 0,
            0x00, 0xFF, 0x2F, 0x00
        };
        mid.insert(mid.end(), {'M','T','r','k'});
        push_be32(mid, sizeof(trk));
        mid.insert(mid.end(), trk, trk + sizeof(trk));

        auto s = mux.open_memory(mid.data(), mid.size(), "mid");
        CHECK(s != nullptr);
        if (s) {
            CHECK(std::strcmp(s->info().container, "midi") == 0);
            CHECK(s->info().sample_rate == 44100 && s->info().channels == 2);
            CHECK((s->info().flags & kKrnlAudioSynthesized) != 0);
            int16_t buf[512 * 2];
            size_t total = 0;
            int32_t peak = 0;
            while (size_t got = s->read_s16le(buf, 512, 44100, 2)) {
                total += got;
                for (size_t i = 0; i < got * 2; ++i) {
                    const int32_t a = buf[i] < 0 ? -buf[i] : buf[i];
                    if (a > peak) peak = a;
                }
                if (total > 88200) break;
            }
            CHECK(total >= 5000 && peak > 100);
        }
    }

    // 6. Runtime custom audio codec plugin registration & dispatch
    {
        struct FakeHandle { size_t left = 64; };
        static const KrnlAudioDecoderPlugin kFakePlugin{
            .abi_version = kKrnlAudioCodecAbiVersion,
            .name = "mockfmt",
            .formats = "mck",
            .probe = [](const uint8_t* d, size_t n, const char*) -> bool {
                return n >= 4 && std::memcmp(d, "MCK1", 4) == 0;
            },
            .open = [](const uint8_t*, size_t, const char*, KrnlAudioInfo* out) -> void* {
                if (out) {
                    std::strcpy(out->container, "mock");
                    std::strcpy(out->codec, "mock_pcm");
                    out->sample_rate = 48000;
                    out->channels = 1;
                    out->bits_per_sample = 16;
                }
                return new FakeHandle{};
            },
            .read_f32 = [](void* h, float* dst, size_t max_frames) -> size_t {
                auto* fh = static_cast<FakeHandle*>(h);
                const size_t n = std::min(fh->left, max_frames);
                for (size_t i = 0; i < n; ++i) dst[i] = 0.5f;
                fh->left -= n;
                return n;
            },
            .seek_us = nullptr,
            .close = [](void* h) { delete static_cast<FakeHandle*>(h); },
        };
        CHECK(ops->register_plugin(&kFakePlugin));
        const uint8_t raw[8] = {'M','C','K','1', 0,0,0,0};
        KrnlAudioInfo pinfo{};
        void* ps = ops->open_mem(raw, sizeof(raw), "mck", nullptr, &pinfo);
        CHECK(ps != nullptr);
        if (ps) {
            CHECK(std::strcmp(pinfo.codec, "mock_pcm") == 0);
            int16_t out[64]{};
            CHECK(ops->read_s16le(ps, out, 64, 48000, 1) == 64);
            CHECK(out[0] > 16000 && out[0] < 16500);
            ops->close(ps);
        }
        char pbuf[1024]{};
        ops->list_codecs(pbuf, sizeof(pbuf));
        CHECK(std::strstr(pbuf, "mockfmt(mck)") != nullptr);
    }

    // 7. Unified KrnlMediaOps: full A/V fMP4 (H.264 + AAC-LC) auto-multiplexing + seek
    const KrnlMediaOps* mops = krnl_media_ops();
    CHECK(mops != nullptr && mops->abi_version == kKrnlMediaAbiVersion);
    {
        media::SyntheticVideoCapture vcap;
        media::VideoCaptureConfig vcfg;
        vcfg.width = 64; vcfg.height = 48; vcfg.fps = 30;
        CHECK(vcap.open(vcfg));
        media::VideoFrame vf;
        CHECK(vcap.capture_frame(vf));

        media::H264VideoEncoder h264_enc;
        media::VideoEncoderConfig vecfg;
        vecfg.width = 64; vecfg.height = 48; vecfg.fps = 30; vecfg.qp = 24;
        CHECK(h264_enc.open(vecfg));
        media::Packet vpkt;
        CHECK(h264_enc.encode_rgba(vf.rgba.data(), vf.width * 4u, 0, vpkt, true, media::H264Format::Avcc));

        media::AacAudioEncoder aac_enc;
        media::AudioEncoderConfig aecfg;
        aecfg.sample_rate = 48000; aecfg.channels = 2; aecfg.bitrate_kbps = 128;
        CHECK(aac_enc.open(aecfg));
        std::vector<float> apcm(1024 * 2, 0.25f);
        media::Packet apkt;
        CHECK(aac_enc.encode(apcm.data(), 1024, 0, apkt, false));

        media::Mp4Muxer mp4;
        uint32_t vtid = mp4.add_video_track(media::CodecId::H264, 64, 48, 30, h264_enc.extradata());
        uint32_t atid = mp4.add_audio_track(media::CodecId::Aac, 48000, 2, aac_enc.extradata());
        auto fmp4 = mp4.build_init_segment();
        CHECK(mp4.add_sample(vtid, vpkt.data.data(), vpkt.data.size(), 0, 0, 33333, true));
        CHECK(mp4.add_sample(atid, apkt.data.data(), apkt.data.size(), 0, 0, 21333, true));
        auto frag = mp4.flush_fragment();
        fmp4.insert(fmp4.end(), frag.begin(), frag.end());

        KrnlMediaInfo minfo{};
        void* sess = mops->open_media_mem(fmp4.data(), fmp4.size(), kKrnlMediaAllowHwVideo, &minfo);
        CHECK(sess != nullptr);
        if (sess) {
            CHECK(std::strcmp(minfo.container, "mp4") == 0);
            CHECK(minfo.has_audio == 1 && minfo.has_video == 1);
            CHECK(std::strcmp(minfo.video.codec, "h264") == 0 && minfo.video.width == 64 && minfo.video.height == 48);
            CHECK(std::strcmp(minfo.audio.codec, "aac") == 0 && minfo.audio.sample_rate == 48000);
            bool got_v = false, got_a = false;
            for (int step = 0; step < 16; ++step) {
                KrnlAudioFrameView af{};
                KrnlVideoFrameView vfv{};
                const uint32_t kind = mops->media_step(sess, &af, &vfv);
                if (kind == kKrnlMediaStepEof) break;
                if (kind == kKrnlMediaStepVideo) {
                    CHECK(vfv.rgba != nullptr && vfv.width == 64 && vfv.height == 48 && vfv.stride == 64 * 4);
                    got_v = true;
                } else if (kind == kKrnlMediaStepAudio) {
                    CHECK(af.samples != nullptr && af.frames == 1024 && af.channels == 2);
                    got_a = true;
                }
            }
            CHECK(got_v && got_a);
            CHECK(mops->media_seek_us(sess, 0));
            mops->media_close(sess);
        }
    }

    // 8. Unified KrnlMediaOps: auto-probing image decode (built-in QOI + custom image plugin)
    {
        media::ImageFrame src;
        src.width = 4; src.height = 4; src.format = media::PixelFormat::Rgba8;
        src.pixels.resize(4 * 4 * 4);
        for (size_t i = 0; i < 16; ++i) {
            src.pixels[i * 4 + 0] = 0x11;
            src.pixels[i * 4 + 1] = 0x88;
            src.pixels[i * 4 + 2] = 0xEE;
            src.pixels[i * 4 + 3] = 0xFF;
        }
        std::vector<uint8_t> qoi;
        CHECK(media::encode_qoi(src.pixels.data(), src.width, src.height, qoi));
        KrnlImageInfo iinfo{};
        CHECK(mops->probe_image(qoi.data(), qoi.size(), &iinfo));
        CHECK(std::strcmp(iinfo.codec, "qoi") == 0 && iinfo.width == 4 && iinfo.height == 4);
        KrnlDecodedImage dimg{};
        CHECK(mops->decode_image(qoi.data(), qoi.size(), &dimg));
        CHECK(dimg.rgba != nullptr && dimg.width == 4 && dimg.height == 4);
        CHECK(dimg.rgba[0] == 0x11 && dimg.rgba[1] == 0x88 && dimg.rgba[2] == 0xEE && dimg.rgba[3] == 0xFF);
        mops->free_image(&dimg);

        // Register custom image plugin & custom video plugin
        static const KrnlImageDecoderPlugin kMockImgPlugin{
            .abi_version = kKrnlMediaAbiVersion,
            .name = "mockimg",
            .formats = "mki",
            .probe = [](const uint8_t* d, size_t n, KrnlImageInfo* out) -> bool {
                if (n < 4 || std::memcmp(d, "MKI1", 4) != 0) return false;
                if (out) { std::strcpy(out->codec, "mockimg"); out->width = 2; out->height = 2; out->has_alpha = 1; }
                return true;
            },
            .decode = [](const uint8_t*, size_t, uint8_t** out_rgba, uint32_t* w, uint32_t* h, void (**free_fn)(void*)) -> bool {
                auto* p = static_cast<uint8_t*>(std::malloc(2 * 2 * 4));
                std::memset(p, 0xAB, 2 * 2 * 4);
                *out_rgba = p; *w = 2; *h = 2; *free_fn = std::free;
                return true;
            },
        };
        CHECK(mops->register_image_plugin(&kMockImgPlugin));
        const uint8_t mki[4] = {'M','K','I','1'};
        KrnlDecodedImage mimg{};
        CHECK(mops->decode_image(mki, sizeof(mki), &mimg));
        CHECK(mimg.rgba != nullptr && mimg.width == 2 && mimg.height == 2 && mimg.rgba[0] == 0xAB);
        mops->free_image(&mimg);

        static const KrnlVideoDecoderPlugin kMockVidPlugin{
            .abi_version = kKrnlMediaAbiVersion,
            .name = "mockvid",
            .codecs = "theora",
            .supports = [](const char* c) -> bool { return c && std::strcmp(c, "theora") == 0; },
            .open = [](const char*, uint32_t, uint32_t, const uint8_t*, size_t, uint32_t* hw) -> void* {
                if (hw) *hw = 1;
                return new std::vector<uint8_t>(4 * 4 * 4, 0x77);
            },
            .decode = [](void* h, const uint8_t*, size_t, int64_t pts, uint8_t** rgba, uint32_t* w, uint32_t* ht, int64_t* opts) -> bool {
                auto* buf = static_cast<std::vector<uint8_t>*>(h);
                *rgba = buf->data(); *w = 4; *ht = 4; *opts = pts;
                return true;
            },
            .reset = nullptr,
            .close = [](void* h) { delete static_cast<std::vector<uint8_t>*>(h); },
        };
        CHECK(mops->register_video_plugin(&kMockVidPlugin));
        media::StreamInfo tst{};
        tst.type = media::MediaType::Video; tst.codec = media::CodecId::Theora;
        bool is_hw = false;
        auto tdec = media::MediaCodecMux::instance().create_video_decoder_auto(tst, true, &is_hw);
        CHECK(tdec != nullptr && is_hw);
        if (tdec) {
            media::Packet tp{}; tp.data = {1, 2, 3}; tp.pts_us = 12345;
            media::VideoFrame tvf{};
            CHECK(tdec->decode(tp, tvf) && tvf.valid() && tvf.width == 4 && tvf.height == 4 && tvf.rgba[0] == 0x77 && tvf.pts_us == 12345);
        }
        char lbuf[1536]{};
        mops->list_codecs(lbuf, sizeof(lbuf));
        CHECK(std::strstr(lbuf, "video:mockvid(theora)") != nullptr);
        CHECK(std::strstr(lbuf, "image:mockimg(mki)") != nullptr);
    }
}

} // namespace

int main() {
    test_pcm_silence();
    test_yuy2_layout();
    test_image_codecs_and_prober();
    test_wav_demux_decode_and_resample();
    test_native_flac_demux_and_decode();
    test_mp4_webm_ogg_ivf_annexb_demuxers();
    test_postproc_filters();
    test_aac_and_opus_decoders();
    test_h264_video_decoder();
    test_video_queue();
    test_vp9_and_av1_video_decoders();
    test_capture_encode_mux_rtmp_webrtc();
    test_audio_codec_mux();
    std::printf("krnl/lib/media tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
