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

#include "AlacDecoder.h"

#include <string.h>

#include <algorithm>

namespace android {

namespace {

// Element tags of a packet.
enum : uint32_t {
    TAG_SCE = 0,  // one channel
    TAG_CPE = 1,  // two channels
    TAG_CCE = 2,  // coupling channel, not used by ALAC
    TAG_LFE = 3,  // one channel
    TAG_DSE = 4,  // data to skip
    TAG_PCE = 5,  // program config, not used by ALAC
    TAG_FIL = 6,  // padding to skip
    TAG_END = 7,
};

constexpr uint32_t kTagBits = 3;

// Adaptive Golomb-Rice coder.
constexpr uint32_t kHistoryShift = 9;
constexpr uint32_t kMaxPrefix = 9;
constexpr uint32_t kMaxHistoryStep = 0xffff;
constexpr uint32_t kZeroRunHistory = 128;
constexpr uint32_t kZeroRunBits = 16;

// Predictor order that stands for "difference from the previous sample".
constexpr uint32_t kOrderDelta = 31;

constexpr size_t kConfigSize = 24;
constexpr size_t kAtomSize = 12;

// android.media.AudioFormat.CHANNEL_OUT_*
enum : uint32_t {
    CHANNEL_OUT_FL = 0x4,
    CHANNEL_OUT_FR = 0x8,
    CHANNEL_OUT_FC = 0x10,
    CHANNEL_OUT_LFE = 0x20,
    CHANNEL_OUT_BL = 0x40,
    CHANNEL_OUT_BR = 0x80,
    CHANNEL_OUT_FLC = 0x100,
    CHANNEL_OUT_FRC = 0x200,
    CHANNEL_OUT_BC = 0x400,
};

// The channel count of the cookie defines the layout. Android orders channels by the bits above.
constexpr uint32_t kChannelMasks[AlacDecoder::kMaxChannels] = {
    CHANNEL_OUT_FL,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR | CHANNEL_OUT_FC,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR | CHANNEL_OUT_FC | CHANNEL_OUT_BC,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR | CHANNEL_OUT_FC | CHANNEL_OUT_BL | CHANNEL_OUT_BR,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR | CHANNEL_OUT_FC | CHANNEL_OUT_LFE | CHANNEL_OUT_BL
            | CHANNEL_OUT_BR,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR | CHANNEL_OUT_FC | CHANNEL_OUT_LFE | CHANNEL_OUT_BL
            | CHANNEL_OUT_BR | CHANNEL_OUT_BC,
    CHANNEL_OUT_FL | CHANNEL_OUT_FR | CHANNEL_OUT_FC | CHANNEL_OUT_LFE | CHANNEL_OUT_BL
            | CHANNEL_OUT_BR | CHANNEL_OUT_FLC | CHANNEL_OUT_FRC,
};

// Position in the Android order of every channel of a packet.
constexpr uint8_t kChannelOrder[AlacDecoder::kMaxChannels][AlacDecoder::kMaxChannels] = {
    { 0 },                       // C
    { 0, 1 },                    // L R
    { 2, 0, 1 },                 // C L R
    { 2, 0, 1, 3 },              // C L R Cs
    { 2, 0, 1, 3, 4 },           // C L R Ls Rs
    { 2, 0, 1, 4, 5, 3 },        // C L R Ls Rs LFE
    { 2, 0, 1, 4, 5, 6, 3 },     // C L R Ls Rs Cs LFE
    { 2, 6, 7, 0, 1, 4, 5, 3 },  // C Lc Rc L R Ls Rs LFE
};

uint32_t readBe32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

bool isAtom(const uint8_t *data, size_t size, const char *type) {
    return size >= kAtomSize && memcmp(data + 4, type, 4) == 0;
}

uint32_t countLeadingZeros(uint32_t value) {
    return value == 0 ? 32 : __builtin_clz(value);
}

// The reference decoder relies on 32-bit arithmetic that wraps around. Here sums are 64-bit, so
// they never overflow, and the result is reduced to the same 32 bits.
int32_t wrap32(int64_t value) {
    return static_cast<int32_t>(static_cast<uint32_t>(value));
}

// @param bits 1..32
int32_t signExtend(int32_t value, uint32_t bits) {
    const uint32_t shift = 32 - bits;
    return static_cast<int32_t>(static_cast<uint32_t>(value) << shift) >> shift;
}

}  // namespace

/** Reads bits, the most significant first. Zeros follow the end of the data. */
class AlacDecoder::BitReader {
public:
    BitReader(const uint8_t *data, size_t size)
        : mData(data), mSize(size), mEnd((uint64_t)size * 8), mPos(0) {}

    // Number of unread bits.
    uint64_t left() const { return mPos < mEnd ? mEnd - mPos : 0; }

    // True if more was read than there was.
    bool overrun() const { return mPos > mEnd; }

    // @param count 0..32
    uint32_t peek(uint32_t count) const {
        if (count == 0) {
            return 0;
        }
        const uint64_t offset = mPos / 8;
        uint64_t window = 0;
        if (offset + 8 <= mSize) {
            memcpy(&window, mData + offset, 8);
            window = __builtin_bswap64(window);
        } else {
            for (uint64_t i = 0; i < 8; ++i) {
                window = (window << 8) | (offset + i < mSize ? mData[offset + i] : 0);
            }
        }
        return static_cast<uint32_t>((window << (mPos % 8)) >> (64 - count));
    }

    void skip(uint64_t count) { mPos += count; }

    uint32_t read(uint32_t count) {
        const uint32_t value = peek(count);
        skip(count);
        return value;
    }

    // One symbol of the Golomb-Rice coder.
    // @param escapeBits size of a value that is too large for the coder
    uint32_t readSymbol(uint32_t multiplier, uint32_t k, uint32_t escapeBits) {
        const uint32_t prefix = countLeadingZeros(~peek(32));
        if (prefix >= kMaxPrefix) {
            skip(kMaxPrefix);
            return read(escapeBits);
        }
        skip(prefix + 1);
        if (k == 1) {
            return prefix;
        }
        const uint32_t suffix = peek(k);
        if (suffix < 2) {
            skip(k - 1);
            return prefix * multiplier;
        }
        skip(k);
        return prefix * multiplier + suffix - 1;
    }

private:
    const uint8_t *mData;
    size_t mSize;
    uint64_t mEnd;
    uint64_t mPos;
};

AlacDecoder::Status AlacDecoder::configure(const uint8_t *cookie, size_t size) {
    if (cookie == nullptr) {
        return Status::MALFORMED;
    }
    if (isAtom(cookie, size, "frma")) {
        cookie += kAtomSize;
        size -= kAtomSize;
    }
    if (isAtom(cookie, size, "alac")) {
        cookie += kAtomSize;
        size -= kAtomSize;
    }
    if (size < kConfigSize) {
        return Status::MALFORMED;
    }

    // 4 compatibleVersion, 10 maxRun, 12 maxFrameBytes and 16 avgBitRate are not needed.
    const uint8_t compatibleVersion = cookie[4];
    const Config config = {
        .frameLength = readBe32(cookie),
        .bitDepth = cookie[5],
        .riceHistoryMult = cookie[6],
        .riceInitialHistory = cookie[7],
        .riceLimit = cookie[8],
        .channelCount = cookie[9],
        .sampleRate = readBe32(cookie + 20),
    };
    if (compatibleVersion != 0) {
        return Status::UNSUPPORTED;
    }
    if (config.frameLength == 0 || config.channelCount == 0
            || config.riceLimit == 0 || config.riceLimit > 24) {
        return Status::MALFORMED;
    }
    if (config.frameLength > kMaxFrameLength || config.channelCount > kMaxChannels) {
        return Status::UNSUPPORTED;
    }
    switch (config.bitDepth) {
        case 16:
        case 20:
        case 24:
        case 32:
            break;
        default:
            return Status::UNSUPPORTED;
    }

    mConfig = config;
    mConfigured = true;
    mResidual.assign(config.frameLength, 0);
    for (std::vector<int32_t> &samples : mSamples) {
        samples.assign(config.frameLength, 0);
    }
    mPcm.assign((size_t)config.frameLength * config.channelCount, 0);
    return Status::OK;
}

void AlacDecoder::reset() {
    mConfigured = false;
    mConfig = {};
}

uint32_t AlacDecoder::channelMask() const {
    return mConfigured ? kChannelMasks[mConfig.channelCount - 1] : 0;
}

AlacDecoder::Status AlacDecoder::decode(const uint8_t *data, size_t size, uint32_t *frameCount) {
    *frameCount = 0;
    if (!mConfigured) {
        return Status::NOT_CONFIGURED;
    }

    BitReader bits(data, size);
    uint32_t channel = 0;
    mFrames = 0;
    // The packet is complete with its last channel: what may follow is no audio.
    for (bool end = false; !end && channel < mConfig.channelCount;) {
        if (bits.left() < kTagBits) {
            return Status::MALFORMED;
        }
        const uint32_t tag = bits.read(kTagBits);
        switch (tag) {
            case TAG_SCE:
            case TAG_LFE:
            case TAG_CPE: {
                const uint32_t channels = tag == TAG_CPE ? 2 : 1;
                if (channels > mConfig.channelCount - channel) {
                    return Status::MALFORMED;
                }
                const Status status = decodeElement(&bits, channel, channels);
                if (status != Status::OK) {
                    return status;
                }
                channel += channels;
                break;
            }
            case TAG_DSE: {
                bits.skip(4);  // instance
                const bool align = bits.read(1) != 0;
                uint32_t count = bits.read(8);
                if (count == 255) {
                    count += bits.read(8);
                }
                if (align) {
                    bits.skip(bits.left() % 8);
                }
                bits.skip(count * 8);
                break;
            }
            case TAG_FIL: {
                uint32_t count = bits.read(4);
                if (count == 15) {
                    count += bits.read(8);
                    count -= 1;
                }
                bits.skip(count * 8);
                break;
            }
            case TAG_END:
                end = true;
                break;
            default:
                return Status::UNSUPPORTED;
        }
        if (bits.overrun()) {
            return Status::MALFORMED;
        }
    }
    if (channel == 0) {
        return Status::MALFORMED;
    }

    // Channels that the packet does not have are silent.
    for (; channel < mConfig.channelCount; ++channel) {
        int32_t *out = mPcm.data() + kChannelOrder[mConfig.channelCount - 1][channel];
        for (uint32_t i = 0; i < mFrames; ++i) {
            out[(size_t)i * mConfig.channelCount] = 0;
        }
    }
    *frameCount = mFrames;
    return Status::OK;
}

AlacDecoder::Status AlacDecoder::decodeElement(
        BitReader *bits, uint32_t firstChannel, uint32_t channels) {
    bits->skip(4);  // instance
    if (bits->read(12) != 0) {
        return Status::MALFORMED;
    }
    const bool partial = bits->read(1) != 0;
    // The low bits of a sample may be stored as they are, apart from the coded high bits.
    uint32_t lowBits = bits->read(2) * 8;
    const bool verbatim = bits->read(1) != 0;
    if (lowBits > 16 || lowBits >= mConfig.bitDepth) {
        return Status::MALFORMED;
    }

    const uint32_t frames = partial ? bits->read(32) : mConfig.frameLength;
    if (bits->overrun() || frames == 0 || frames > mConfig.frameLength
            || (mFrames != 0 && frames != mFrames)) {
        return Status::MALFORMED;
    }
    mFrames = frames;

    uint32_t mixShift = 0;
    int32_t mixWeight = 0;
    BitReader lowReader = *bits;
    if (verbatim) {
        lowBits = 0;
        if (bits->left() < (uint64_t)frames * channels * mConfig.bitDepth) {
            return Status::MALFORMED;
        }
        for (uint32_t i = 0; i < frames; ++i) {
            for (uint32_t ch = 0; ch < channels; ++ch) {
                mSamples[ch][i] = signExtend(
                        static_cast<int32_t>(bits->read(mConfig.bitDepth)), mConfig.bitDepth);
            }
        }
    } else {
        // The difference of two channels takes one more bit.
        const uint32_t sampleBits = mConfig.bitDepth - lowBits + (channels - 1);
        if (sampleBits > 32) {
            return Status::UNSUPPORTED;
        }
        mixShift = bits->read(8);
        mixWeight = static_cast<int8_t>(bits->read(8));
        if (channels == 1) {
            mixWeight = 0;
        } else if (mixWeight != 0 && mixShift > 31) {
            return Status::MALFORMED;
        }

        struct {
            uint32_t mode;
            uint32_t shift;
            uint32_t historyMult;
            uint32_t order;
            int16_t coefs[32];
        } params[2];
        for (uint32_t ch = 0; ch < channels; ++ch) {
            params[ch].mode = bits->read(4);
            params[ch].shift = bits->read(4);
            params[ch].historyMult = mConfig.riceHistoryMult * bits->read(3) / 4;
            params[ch].order = bits->read(5);
            for (uint32_t i = 0; i < params[ch].order; ++i) {
                params[ch].coefs[i] = static_cast<int16_t>(bits->read(16));
            }
            if (params[ch].shift == 0 && params[ch].order != 0 && params[ch].order != kOrderDelta) {
                return Status::MALFORMED;
            }
        }

        lowReader = *bits;
        bits->skip((uint64_t)frames * channels * lowBits);

        for (uint32_t ch = 0; ch < channels; ++ch) {
            if (!decodeResidual(bits, mConfig, params[ch].historyMult, sampleBits, frames,
                                mResidual.data())) {
                return Status::MALFORMED;
            }
            if (params[ch].mode != 0) {
                predict(mResidual.data(), mResidual.data(), frames, nullptr, kOrderDelta, 0,
                        sampleBits);
            }
            predict(mResidual.data(), mSamples[ch].data(), frames, params[ch].coefs,
                    params[ch].order, params[ch].shift, sampleBits);
        }
    }

    const uint32_t leftJustify = 32 - mConfig.bitDepth;
    const uint8_t *order = &kChannelOrder[mConfig.channelCount - 1][firstChannel];
    int32_t *out = mPcm.data();
    for (uint32_t i = 0; i < frames; ++i, out += mConfig.channelCount) {
        int32_t sample[2] = { mSamples[0][i], channels == 2 ? mSamples[1][i] : 0 };
        if (mixWeight != 0) {
            const int32_t side = sample[1];
            sample[0] = wrap32((int64_t)sample[0] + side
                               - (wrap32((int64_t)mixWeight * side) >> mixShift));
            sample[1] = wrap32((int64_t)sample[0] - side);
        }
        for (uint32_t ch = 0; ch < channels; ++ch) {
            const uint32_t high = static_cast<uint32_t>(sample[ch]) << lowBits;
            out[order[ch]] = static_cast<int32_t>((high | lowReader.read(lowBits)) << leftJustify);
        }
    }
    return Status::OK;
}

// static
bool AlacDecoder::decodeResidual(
        BitReader *bits, const Config &config, uint32_t historyMult, uint32_t sampleBits,
        uint32_t frames, int32_t *out) {
    uint32_t history = config.riceInitialHistory;
    uint32_t afterZeroRun = 0;
    for (uint32_t i = 0; i < frames;) {
        if (bits->left() == 0) {
            return false;
        }
        const uint32_t k = std::min<uint32_t>(
                31 - countLeadingZeros((history >> kHistoryShift) + 3), config.riceLimit);
        const uint32_t symbol = bits->readSymbol((1u << k) - 1, k, sampleBits);

        // The lowest bit is the sign. The value after a run of zeros is not zero.
        const uint64_t value = (uint64_t)symbol + afterZeroRun;
        const int64_t magnitude = static_cast<int64_t>((value + 1) / 2);
        out[i++] = wrap32((value & 1) != 0 ? -magnitude : magnitude);

        if (symbol > kMaxHistoryStep) {
            history = kMaxHistoryStep;
        } else {
            // historyMult is below 1 << kHistoryShift, so this is never negative.
            const uint32_t decay =
                    static_cast<uint32_t>((uint64_t)historyMult * history) >> kHistoryShift;
            history = static_cast<uint32_t>(historyMult * value + (history - decay));
        }

        afterZeroRun = 0;
        if (history < kZeroRunHistory && i < frames) {
            const uint32_t runK = countLeadingZeros(history) - 24 + ((history + 16) >> 6);
            const uint32_t multiplier = ((1u << runK) - 1) & ((1u << config.riceLimit) - 1);
            const uint32_t run = bits->readSymbol(multiplier, runK, kZeroRunBits);
            if (run > frames - i) {
                return false;
            }
            std::fill_n(out + i, run, 0);
            i += run;
            afterZeroRun = 1;
            history = 0;
        }
    }
    return !bits->overrun();
}

// static
void AlacDecoder::predict(
        const int32_t *residual, int32_t *out, uint32_t frames, int16_t *coefs, uint32_t order,
        uint32_t shift, uint32_t sampleBits) {
    if (order == 0) {
        std::copy_n(residual, frames, out);
        return;
    }

    out[0] = residual[0];
    const uint32_t warmUp = order == kOrderDelta ? frames : std::min(order + 1, frames);
    for (uint32_t i = 1; i < warmUp; ++i) {
        out[i] = signExtend(wrap32((int64_t)residual[i] + out[i - 1]), sampleBits);
    }

    // The predictor works on the difference from the oldest sample it sees, and adapts its
    // coefficients to the sign of the error after every sample.
    const int64_t rounding = warmUp < frames ? (int64_t)1 << (shift - 1) : 0;
    for (uint32_t i = warmUp; i < frames; ++i) {
        const int32_t *newest = out + i - 1;
        const int64_t base = out[i - order - 1];

        int64_t sum = rounding;
        for (uint32_t j = 0; j < order; ++j) {
            sum += coefs[j] * (*(newest - j) - base);
        }
        const int32_t error = residual[i];
        out[i] = signExtend(wrap32(error + base + (wrap32(sum) >> shift)), sampleBits);

        if (error == 0) {
            continue;
        }
        const int32_t errorSign = error > 0 ? 1 : -1;
        int64_t remaining = error;
        for (int32_t j = static_cast<int32_t>(order) - 1; j >= 0; --j) {
            const int64_t distance = wrap32(base - *(newest - j));
            const int32_t sign = distance > 0 ? 1 : distance < 0 ? -1 : 0;
            coefs[j] = static_cast<int16_t>(coefs[j] - errorSign * sign);
            const int64_t weight = static_cast<int64_t>(order) - j;
            remaining -= weight * ((errorSign * sign * distance) >> shift);
            if (errorSign > 0 ? remaining <= 0 : remaining >= 0) {
                break;
            }
        }
    }
}

}  // namespace android
