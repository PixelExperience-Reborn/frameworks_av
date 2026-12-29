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

//#define LOG_NDEBUG 0
#define LOG_TAG "C2SoftAlacDec"
#include <log/log.h>

#include <algorithm>

#include <media/stagefright/foundation/MediaDefs.h>

#include <C2PlatformSupport.h>
#include <SimpleC2Interface.h>

#include "C2SoftAlacDec.h"

namespace android {

namespace {

constexpr char COMPONENT_NAME[] = "c2.android.alac.decoder";

constexpr uint32_t kMaxSampleRate = 384000;
constexpr uint32_t kMaxBitrate = 100000000;

// An incompressible packet of the reference encoder: 4096 frames of 8 channels of 32 bits, and the
// headers of the elements.
constexpr uint32_t kMaxPacketSize = 4096 * AlacDecoder::kMaxChannels * sizeof(int32_t) + 256;

void convert(const int32_t *in, size_t count, float *out) {
    constexpr float kScale = 1.0f / (1u << 31);
    std::transform(in, in + count, out, [](int32_t sample) { return sample * kScale; });
}

void convert(const int32_t *in, size_t count, int16_t *out) {
    std::transform(in, in + count, out, [](int32_t sample) { return (int16_t)(sample >> 16); });
}

void fillEmptyWork(const std::unique_ptr<C2Work> &work) {
    work->worklets.front()->output.flags = work->input.flags;
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;
    work->workletsProcessed = 1u;
}

}  // namespace

class C2SoftAlacDec::IntfImpl : public SimpleInterface<void>::BaseParams {
public:
    explicit IntfImpl(const std::shared_ptr<C2ReflectorHelper> &helper)
        : SimpleInterface<void>::BaseParams(
                helper,
                COMPONENT_NAME,
                C2Component::KIND_DECODER,
                C2Component::DOMAIN_AUDIO,
                MEDIA_MIMETYPE_AUDIO_ALAC) {
        noPrivateBuffers();
        noInputReferences();
        noOutputReferences();
        noInputLatency();
        noTimeStretch();
        setDerivedInstance(this);

        addParameter(
                DefineParam(mAttrib, C2_PARAMKEY_COMPONENT_ATTRIBUTES)
                .withConstValue(new C2ComponentAttributesSetting(
                    C2Component::ATTRIB_IS_TEMPORAL))
                .build());

        addParameter(
                DefineParam(mSampleRate, C2_PARAMKEY_SAMPLE_RATE)
                .withDefault(new C2StreamSampleRateInfo::output(0u, 44100))
                .withFields({C2F(mSampleRate, value).inRange(1, kMaxSampleRate)})
                .withSetter((Setter<decltype(*mSampleRate)>::StrictValueWithNoDeps))
                .build());

        addParameter(
                DefineParam(mChannelCount, C2_PARAMKEY_CHANNEL_COUNT)
                .withDefault(new C2StreamChannelCountInfo::output(0u, 2))
                .withFields({C2F(mChannelCount, value).inRange(1, AlacDecoder::kMaxChannels)})
                .withSetter(Setter<decltype(*mChannelCount)>::StrictValueWithNoDeps)
                .build());

        addParameter(
                DefineParam(mChannelMask, C2_PARAMKEY_CHANNEL_MASK)
                .withDefault(new C2StreamChannelMaskInfo::output(0u, 0))
                .withFields({C2F(mChannelMask, value).inRange(0, 4294967292)})
                .withSetter(Setter<decltype(*mChannelMask)>::StrictValueWithNoDeps)
                .build());

        addParameter(
                DefineParam(mBitrate, C2_PARAMKEY_BITRATE)
                .withDefault(new C2StreamBitrateInfo::input(0u, 1411200))
                .withFields({C2F(mBitrate, value).inRange(1, kMaxBitrate)})
                .withSetter(Setter<decltype(*mBitrate)>::NonStrictValueWithNoDeps)
                .build());

        addParameter(
                DefineParam(mInputMaxBufSize, C2_PARAMKEY_INPUT_MAX_BUFFER_SIZE)
                .withConstValue(new C2StreamMaxBufferSizeInfo::input(0u, kMaxPacketSize))
                .build());

        addParameter(
                DefineParam(mPcmEncodingInfo, C2_PARAMKEY_PCM_ENCODING)
                .withDefault(new C2StreamPcmEncodingInfo::output(0u, C2Config::PCM_16))
                .withFields({C2F(mPcmEncodingInfo, value).oneOf({
                     C2Config::PCM_16,
                     C2Config::PCM_FLOAT})
                })
                .withSetter((Setter<decltype(*mPcmEncodingInfo)>::StrictValueWithNoDeps))
                .build());
    }

    int32_t getPcmEncodingInfo() const { return mPcmEncodingInfo->value; }

private:
    std::shared_ptr<C2StreamSampleRateInfo::output> mSampleRate;
    std::shared_ptr<C2StreamChannelCountInfo::output> mChannelCount;
    std::shared_ptr<C2StreamChannelMaskInfo::output> mChannelMask;
    std::shared_ptr<C2StreamBitrateInfo::input> mBitrate;
    std::shared_ptr<C2StreamMaxBufferSizeInfo::input> mInputMaxBufSize;
    std::shared_ptr<C2StreamPcmEncodingInfo::output> mPcmEncodingInfo;
};

C2SoftAlacDec::C2SoftAlacDec(
        const char *name,
        c2_node_id_t id,
        const std::shared_ptr<IntfImpl> &intfImpl)
    : SimpleC2Component(std::make_shared<SimpleInterface<IntfImpl>>(name, id, intfImpl)),
      mIntf(intfImpl),
      mReportedSampleRate(0),
      mReportedChannelCount(0),
      mHasDecoded(false),
      mSignalledError(false),
      mSignalledOutputEos(false) {
}

C2SoftAlacDec::~C2SoftAlacDec() {
    onRelease();
}

c2_status_t C2SoftAlacDec::onInit() {
    return onStop();
}

c2_status_t C2SoftAlacDec::onStop() {
    mDecoder.reset();
    mReportedSampleRate = 0;
    mReportedChannelCount = 0;
    mHasDecoded = false;
    mSignalledError = false;
    mSignalledOutputEos = false;
    return C2_OK;
}

void C2SoftAlacDec::onReset() {
    (void)onStop();
}

void C2SoftAlacDec::onRelease() {
}

c2_status_t C2SoftAlacDec::onFlush_sm() {
    // Packets are independent. The magic cookie stays valid: it may not be sent again.
    mSignalledError = false;
    mSignalledOutputEos = false;
    return C2_OK;
}

c2_status_t C2SoftAlacDec::configure(
        const uint8_t *cookie, size_t size, const std::unique_ptr<C2Work> &work) {
    const AlacDecoder::Status status = mDecoder.configure(cookie, size);
    if (status != AlacDecoder::Status::OK) {
        ALOGE("magic cookie of %zu bytes not accepted, status %d", size, (int)status);
        return C2_CORRUPTED;
    }
    const AlacDecoder::Config &config = mDecoder.config();
    if (config.sampleRate == mReportedSampleRate && config.channelCount == mReportedChannelCount) {
        return C2_OK;
    }
    ALOGD("%u Hz, %u channels, %u bits, %u frames per packet", config.sampleRate,
          config.channelCount, config.bitDepth, config.frameLength);

    C2StreamSampleRateInfo::output sampleRateInfo(0u, config.sampleRate);
    C2StreamChannelCountInfo::output channelCountInfo(0u, config.channelCount);
    C2StreamChannelMaskInfo::output channelMaskInfo(0u, mDecoder.channelMask());
    std::vector<std::unique_ptr<C2SettingResult>> failures;
    c2_status_t err = mIntf->config(
            { &sampleRateInfo, &channelCountInfo, &channelMaskInfo }, C2_MAY_BLOCK, &failures);
    if (err != C2_OK) {
        ALOGE("config update failed: %d", err);
        return C2_CORRUPTED;
    }
    C2FrameData &output = work->worklets.front()->output;
    output.configUpdate.push_back(C2Param::Copy(sampleRateInfo));
    output.configUpdate.push_back(C2Param::Copy(channelCountInfo));
    output.configUpdate.push_back(C2Param::Copy(channelMaskInfo));
    mReportedSampleRate = config.sampleRate;
    mReportedChannelCount = config.channelCount;
    return C2_OK;
}

void C2SoftAlacDec::process(
        const std::unique_ptr<C2Work> &work,
        const std::shared_ptr<C2BlockPool> &pool) {
    // Initialize output work
    work->result = C2_OK;
    work->workletsProcessed = 1u;
    work->worklets.front()->output.configUpdate.clear();
    work->worklets.front()->output.flags = work->input.flags;

    if (mSignalledError || mSignalledOutputEos) {
        work->result = C2_BAD_VALUE;
        return;
    }

    C2ReadView rView = mDummyReadView;
    size_t inSize = 0u;
    if (!work->input.buffers.empty()) {
        rView = work->input.buffers[0]->data().linearBlocks().front().map().get();
        inSize = rView.capacity();
        if (inSize && rView.error()) {
            ALOGE("read view map failed %d", rView.error());
            work->result = C2_CORRUPTED;
            return;
        }
    }
    const bool eos = (work->input.flags & C2FrameData::FLAG_END_OF_STREAM) != 0;
    const bool codecConfig = (work->input.flags & C2FrameData::FLAG_CODEC_CONFIG) != 0;

    ALOGV("in buffer attr. size %zu timestamp %d frameindex %d", inSize,
          (int)work->input.ordinal.timestamp.peeku(), (int)work->input.ordinal.frameIndex.peeku());

    if (inSize == 0 || codecConfig) {
        if (inSize != 0) {
            const c2_status_t err = configure(rView.data(), inSize, work);
            if (err != C2_OK) {
                mSignalledError = true;
                work->result = err;
                return;
            }
        }
        fillEmptyWork(work);
        if (eos) {
            mSignalledOutputEos = true;
            ALOGV("signalled EOS");
        }
        return;
    }

    uint32_t frames = 0;
    const AlacDecoder::Status status = mDecoder.decode(rView.data(), inSize, &frames);
    const bool concealed = status != AlacDecoder::Status::OK && mHasDecoded;
    if (concealed) {
        // The next packets do not depend on this one: keep the timing and go on.
        ALOGW("packet of %zu bytes replaced with silence, status %d", inSize, (int)status);
        frames = mDecoder.config().frameLength;
    } else if (status != AlacDecoder::Status::OK) {
        ALOGE("packet of %zu bytes not decoded, status %d", inSize, (int)status);
        mSignalledError = true;
        work->result = C2_CORRUPTED;
        return;
    }
    mHasDecoded = true;

    const bool outputFloat = mIntf->getPcmEncodingInfo() == C2Config::PCM_FLOAT;
    const size_t sampleCount = (size_t)frames * mDecoder.config().channelCount;
    const size_t outSize = sampleCount * (outputFloat ? sizeof(float) : sizeof(int16_t));

    std::shared_ptr<C2LinearBlock> block;
    C2MemoryUsage usage = { C2MemoryUsage::CPU_READ, C2MemoryUsage::CPU_WRITE };
    c2_status_t err = pool->fetchLinearBlock(outSize, usage, &block);
    if (err != C2_OK) {
        ALOGE("fetchLinearBlock for Output failed with status %d", err);
        work->result = C2_NO_MEMORY;
        return;
    }
    C2WriteView wView = block->map().get();
    if (wView.error()) {
        ALOGE("write view map failed %d", wView.error());
        work->result = C2_CORRUPTED;
        return;
    }
    if (concealed) {
        std::fill_n(wView.data(), outSize, 0);
    } else if (outputFloat) {
        convert(mDecoder.pcm(), sampleCount, reinterpret_cast<float *>(wView.data()));
    } else {
        convert(mDecoder.pcm(), sampleCount, reinterpret_cast<int16_t *>(wView.data()));
    }

    ALOGV("out buffer attr. size %zu", outSize);
    work->worklets.front()->output.flags = work->input.flags;
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.buffers.push_back(createLinearBuffer(block, 0, outSize));
    work->worklets.front()->output.ordinal = work->input.ordinal;
    if (eos) {
        mSignalledOutputEos = true;
        ALOGV("signalled EOS");
    }
}

c2_status_t C2SoftAlacDec::drain(
        uint32_t drainMode,
        const std::shared_ptr<C2BlockPool> &pool) {
    (void) pool;
    if (drainMode == NO_DRAIN) {
        ALOGW("drain with NO_DRAIN: no-op");
        return C2_OK;
    }
    if (drainMode == DRAIN_CHAIN) {
        ALOGW("DRAIN_CHAIN not supported");
        return C2_OMITTED;
    }
    return C2_OK;
}

class C2SoftAlacDecFactory : public C2ComponentFactory {
public:
    C2SoftAlacDecFactory() : mHelper(std::static_pointer_cast<C2ReflectorHelper>(
            GetCodec2PlatformComponentStore()->getParamReflector())) {
    }

    virtual c2_status_t createComponent(
            c2_node_id_t id,
            std::shared_ptr<C2Component>* const component,
            std::function<void(C2Component*)> deleter) override {
        *component = std::shared_ptr<C2Component>(
                new C2SoftAlacDec(COMPONENT_NAME,
                                  id,
                                  std::make_shared<C2SoftAlacDec::IntfImpl>(mHelper)),
                deleter);
        return C2_OK;
    }

    virtual c2_status_t createInterface(
            c2_node_id_t id,
            std::shared_ptr<C2ComponentInterface>* const interface,
            std::function<void(C2ComponentInterface*)> deleter) override {
        *interface = std::shared_ptr<C2ComponentInterface>(
                new SimpleInterface<C2SoftAlacDec::IntfImpl>(
                        COMPONENT_NAME, id, std::make_shared<C2SoftAlacDec::IntfImpl>(mHelper)),
                deleter);
        return C2_OK;
    }

    virtual ~C2SoftAlacDecFactory() override = default;

private:
    std::shared_ptr<C2ReflectorHelper> mHelper;
};

}  // namespace android

__attribute__((cfi_canonical_jump_table))
extern "C" ::C2ComponentFactory* CreateCodec2Factory() {
    ALOGV("in %s", __func__);
    return new ::android::C2SoftAlacDecFactory();
}

__attribute__((cfi_canonical_jump_table))
extern "C" void DestroyCodec2Factory(::C2ComponentFactory* factory) {
    ALOGV("in %s", __func__);
    delete factory;
}
