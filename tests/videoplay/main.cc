// Silent, fixed-rate software and hardware video playback probe for krnl.
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "avc_input.h"
#include "common/video.h"
#include "common/video_surface.h"
#include "SDL/SDL.h"
#include "media/demux.h"
#include "media/video.h"
#include "media/video_queue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long long now_us() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

template<class Decoder>
static int play(media::Demuxer& demux, unsigned id, Decoder& decoder, long fps) {
    constexpr int depth = 5;
    static abi::IoRing rings[depth];
    std::unique_ptr<video::Surface> surfaces[depth];
    media::VideoFrame buffers[depth];
    bool mapped[depth] = {};
    for (int i = 0; i < depth; ++i) {
        usr::ring_init(rings[i]);
        surfaces[i] = std::make_unique<video::Surface>(rings[i]);
    }
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* texture = nullptr;
    SDL_Rect dst{};
    int frames = 0, late = 0;
    unsigned hash = 0;
    long long decode_us = 0, draw_us = 0, playback = 0;
    media::Packet packet;
    using Result = media::VideoQueue::Result;
    auto decode = [&](int slot) {
        auto read = [&] {
            while (demux.read_packet(packet))
                if (packet.stream_index == id) return true;
            return false;
        };
        if (!read()) return Result::End;
        auto& frame = buffers[slot];
        auto& surface = *surfaces[slot];
        bool& direct = mapped[slot];
        const auto t = now_us();
        if constexpr (requires { typename Decoder::Picture; }) {
            const typename Decoder::Picture* pic = nullptr;
            for (;;) {
                if (!decoder.decode_native(packet, pic)) return Result::Error;
                if (pic) break;
                // Hidden frames update reference slots without filling a presentation slot.
                if (!read()) return Result::End;
            }
            frame.width = pic->width;
            frame.height = pic->height;
            direct = surface.prepare(frame.width, frame.height);
            if (direct) {
                decoder.convert_bgra(*pic, surface.rows());
            } else {
                frame.rgba.resize(size_t(frame.width) * frame.height * 4);
                decoder.convert_rgba(*pic, frame.rgba.data(), frame.width * 4);
            }
        } else if (!decoder.decode(packet, frame) || !frame.valid()) return Result::Error;
        decode_us += now_us() - t;
        return Result::Frame;
    };
    auto show = [&](int slot) {
        const auto& frame = buffers[slot];
        auto& surface = *surfaces[slot];
        const bool direct = mapped[slot];
        if (!frames) {
            if (direct) printf("software decode %dx%d direct XRGB\n", int(frame.width), int(frame.height));
            playback = now_us();
        }
        const auto t = now_us();
        // Sample the same RGBA bytes in both paths, ignoring any row padding.
        const size_t row = frame.width * 4;
        for (size_t i = 0; i < row * frame.height; i += 4093) {
            const size_t x = i % row;
            const size_t offset = (x & 1) ? x : x ^ 2;
            hash = hash * 31 + (direct ? surface.rows()[i / row][offset] : frame.rgba[i]);
        }
        if (direct) {
            if (!surface.present()) return false;
        } else {
            if (!renderer) renderer = SDL_CreateRenderer(nullptr, -1, 0);
            if (!renderer) return false;
            if (!texture || dst.w != int(frame.width) || dst.h != int(frame.height)) {
                SDL_DestroyTexture(texture);
                dst = {0, 0, int(frame.width), int(frame.height)};
                texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888,
                                            SDL_TEXTUREACCESS_STREAMING, dst.w, dst.h);
                printf("software decode %dx%d\n", dst.w, dst.h);
            }
            if (!texture || SDL_UpdateTexture(texture, nullptr, frame.rgba.data(), 4 * dst.w) ||
                SDL_RenderCopy(renderer, texture, nullptr, &dst)) {
                printf("Render failed at frame %d\n", frames);
                return false;
            }
            SDL_RenderPresent(renderer);
        }
        ++frames;
        draw_us += now_us() - t;
        if (fps) {
            const auto remaining = playback + frames * 1000000LL / fps - now_us();
            if (remaining < 0) ++late;
            else if (remaining > 1000) usleep(static_cast<unsigned>(remaining));
        }
        return true;
    };
    media::VideoQueue queue;
    const auto start = now_us();
    const bool ok = queue.play(fps ? depth : 2, fps ? depth : 1, decode, show);
    const auto end = now_us();
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    if (!ok || !frames) {
        printf("Playback failed at frame %d\n", frames);
        return 1;
    }
    printf("timing startup_us=%lld playback_us=%lld\n", playback - start, end - playback);
    printf("frames=%d elapsed_us=%lld decode_us=%lld draw_us=%lld late=%d hash=%x\n",
           frames, end - start, decode_us, draw_us, late, hash);
    return 0;
}

static int hardware(media::Demuxer& demux, unsigned id, long fps, bool overlay) {
    const auto& stream = demux.streams()[id];
    videoplay::AvcInput input;
    if (stream.codec != media::CodecId::H264 || !input.open(stream.extradata)) {
        puts("Hardware mode requires H.264 with one active SPS and PPS");
        return 1;
    }
    static abi::IoRing ring;
    usr::ring_init(ring);
    video::Decoder decoder(ring);
    if (int rc = decoder.open(video::Codec::H264)) {
        printf("Hardware H.264 decoder unavailable (%d)\n", rc);
        return 1;
    }
    auto& display = decoder.device();
    // Handle zero selects the inherited scanout, subject to DRM permissions.
    const uint32_t back = (display.caps & abi::kDrmCapHwScanout) ? decoder.display_surface() : 0;
    if (overlay && !back) {
        puts("No reserved scanout buffer for video display");
        return 1;
    }
    const bool flip = !overlay && back != 0;
    media::Packet packet;
    std::vector<uint8_t> access;
    video::Frame frame{};
    int sent = 0, done = 0, late = 0;
    long long submit_us = 0, present_us = 0;
    bool end = false, ready = false;
    const auto start = now_us();
    while (!end || decoder.pending()) {
        if (!end && decoder.can_submit()) {
            if (!ready) {
                if (!demux.read_packet(packet)) {
                    decoder.drain();
                    end = true;
                    continue;
                }
                if (packet.stream_index != id) continue;
                if (!input.packet(packet.data, access)) {
                    printf("Invalid AVC sample %d\n", sent);
                    return 1;
                }
                ready = true;
            }
            const auto t = now_us();
            const int rc = decoder.submit(access.data(), access.size());
            submit_us += now_us() - t;
            if (!rc) {
                ready = false;
                ++sent;
                continue;
            }
            if (rc != abi::kErrAgain || !decoder.pending()) {
                printf("Hardware submit %d failed (%d)\n", sent, rc);
                return 1;
            }
        }
        const auto t = now_us();
        const auto target = (done & 1) ? 0u : back;
        const int rc = overlay ? decoder.display(frame, back) : decoder.receive_into(frame, target);
        if (rc == abi::kErrAgain) {
            usleep(1000);
            continue;
        }
        const int output = !rc && flip ? display.page_flip(target) : rc;
        if (output) {
            printf("Hardware output %d failed (%d)\n", done, output);
            return 1;
        }
        if (!done) printf("hardware H.264 %ux%u %s\n", frame.width, frame.height, overlay ? "overlay" : flip ? "flip" : "scanout");
        ++done;
        present_us += now_us() - t;
        if (fps) {
            const auto remaining = start + done * 1000000LL / fps - now_us();
            if (remaining < 0) ++late;
            else if (remaining > 1000) usleep(static_cast<unsigned>(remaining));
        }
    }
    printf("frames=%d elapsed_us=%lld submit_us=%lld present_us=%lld late=%d\n",
           done, now_us() - start, submit_us, present_us, late);
    return done && done == sent ? 0 : 1;
}

extern "C" int main(int argc, char** argv) {
    const bool overlay = argc > 1 && !strcmp(argv[1], "--overlay");
    const bool hw = overlay || (argc > 1 && !strcmp(argv[1], "--hardware"));
    if (hw) { --argc; ++argv; }
    char* end = nullptr;
    const long fps = argc == 3 ? strtol(argv[2], &end, 10) : 30;
    if (argc < 2 || argc > 3 || fps < 0 || fps > 240 || (end && (*end || end == argv[2]))) {
        puts("Usage: videoplay [--hardware|--overlay] FILE [fps, 0 for unpaced]");
        return 1;
    }
    FILE* file = fopen(argv[1], "rb");
    if (!file) {
        puts("Cannot open clip");
        return 1;
    }
    constexpr size_t limit = 16u << 20;
    std::vector<uint8_t> bytes(limit + 1);
    const size_t len = fread(bytes.data(), 1, bytes.size(), file);
    const bool io_error = ferror(file);
    fclose(file);
    if (io_error || len == 0 || len > limit) {
        puts("Expected a readable clip of at most 16 MiB");
        return 1;
    }
    auto demux = media::open_demuxer(bytes.data(), len);
    int id = demux ? demux->find_stream(media::MediaType::Video) : -1;
    if (id < 0) {
        puts("No video stream");
        return 1;
    }
    if (hw) return hardware(*demux, id, fps, overlay);
    const auto& stream = demux->streams()[id];
    if (stream.codec == media::CodecId::Av1) {
        auto decoder = std::make_unique<media::Av1VideoDecoder>();
        if (!decoder->open(stream)) return 1;
        return play(*demux, id, *decoder, fps);
    }
    auto decoder = media::create_video_decoder(stream);
    if (!decoder) {
        puts("Decoder unavailable");
        return 1;
    }
    return play(*demux, id, *decoder, fps);
}
