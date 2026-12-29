/*
 * Copyright (C) 2026 The PixelExperience Reborn Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef ANDROID_ALAC_DECODER_H_
#define ANDROID_ALAC_DECODER_H_

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace android {

/**
 * Decoder of the Apple Lossless Audio Codec (ALAC).
 *
 * The bitstream is described by Apple's reference decoder (Apache License 2.0), and the output is
 * bit exact with it. The input is untrusted: every read is checked against the end of the packet
 * and every value that sizes a loop or indexes an array is checked before it is used.
 *
 * A packet does not depend on the packets before it, so there is nothing to flush.
 */
class AlacDecoder {
public:
    static constexpr uint32_t kMaxChannels = 8;
    // The reference encoder always uses 4096.
    static constexpr uint32_t kMaxFrameLength = 16384;

    enum class Status {
        OK,
        NOT_CONFIGURED,  // no valid magic cookie yet
        UNSUPPORTED,     // valid, but not something this decoder handles
        MALFORMED,       // corrupted data
    };

    /** ALACSpecificConfig of the magic cookie. */
    struct Config {
        uint32_t frameLength;
        uint8_t bitDepth;
        uint8_t riceHistoryMult;
        uint8_t riceInitialHistory;
        uint8_t riceLimit;
        uint8_t channelCount;
        uint32_t sampleRate;
    };

    /**
     * Parses the magic cookie: ALACSpecificConfig, optionally after the 'frma' and 'alac' atoms.
     * On failure the decoder keeps the configuration it had.
     */
    Status configure(const uint8_t *cookie, size_t size);

    /** Forgets the magic cookie. */
    void reset();

    bool isConfigured() const { return mConfigured; }
    const Config &config() const { return mConfig; }

    /** Channel mask of the output in the format of android.media.AudioFormat.CHANNEL_OUT_*. */
    uint32_t channelMask() const;

    /**
     * Decodes one packet. The result stays available from pcm() until the next call.
     *
     * @param frameCount number of PCM frames in the packet, never more than config().frameLength
     */
    Status decode(const uint8_t *data, size_t size, uint32_t *frameCount);

    /**
     * Interleaved samples in the channel order of Android. A sample takes the most significant
     * bits of the 32, whatever the bit depth is.
     */
    const int32_t *pcm() const { return mPcm.data(); }

private:
    class BitReader;

    Status decodeElement(BitReader *bits, uint32_t firstChannel, uint32_t channels);
    static bool decodeResidual(BitReader *bits, const Config &config, uint32_t historyMult,
                               uint32_t sampleBits, uint32_t frames, int32_t *out);
    static void predict(const int32_t *residual, int32_t *out, uint32_t frames, int16_t *coefs,
                        uint32_t order, uint32_t shift, uint32_t sampleBits);

    bool mConfigured = false;
    Config mConfig = {};
    uint32_t mFrames = 0;  // of the packet being decoded, 0 until its first element

    std::vector<int32_t> mResidual;
    std::vector<int32_t> mSamples[2];
    std::vector<int32_t> mPcm;
};

}  // namespace android

#endif  // ANDROID_ALAC_DECODER_H_
