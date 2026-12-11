/*
 * SPDX-FileCopyrightText: PixelExperience-Reborn
 * SPDX-License-Identifier: Apache-2.0
 */

// objcpy(WorkBundle*, std::list<std::unique_ptr<C2Work>> const&, BufferPoolSender*) as vendor
// prebuilts built before Android 15 link it.
//
// Up to Android 14, BufferPoolSender was a struct of its own in
// android::hardware::media::c2::V1_0::utils. Android 15 moved it to codec2/common as the
// template ::android::BufferPoolSender<BufferPoolTypes> and made the old name an alias of it,
// which changed the mangled name of this overload. Vendor Codec2 clients built against the old
// header (on mondrian, the Dolby Vision client c2.dolby.client.so of the Android 12 vendor)
// import the old name and fail to load without it.
//
// Both types have the same layout and the same virtual functions in the same order (send(),
// then the destructor), with the same parameter types, and DefaultBufferPoolSender, the
// implementation those clients construct through this library, has not changed. So the old
// symbol hands the same object to the current function.
//
// This file must not include codec2/hidl/1.0/types.h: there BufferPoolSender is the alias, and
// the struct of the old ABI is declared below under the same name.

#include <android/hardware/media/c2/1.0/types.h>
#include <C2Work.h>

#include <list>
#include <memory>

namespace android {
template <typename BufferPoolTypes>
struct BufferPoolSender;
}  // namespace android

namespace android::hardware::media::c2::V1_0::utils {

struct BufferPoolTypes;

// The current function, as codec2/hidl/1.0/types.h declares it.
bool objcpy(WorkBundle* d, const std::list<std::unique_ptr<C2Work>>& s,
            ::android::BufferPoolSender<BufferPoolTypes>* bpSender);

// The struct of the old ABI, used only for its name.
struct BufferPoolSender;

__attribute__((visibility("default")))
bool objcpy(WorkBundle* d, const std::list<std::unique_ptr<C2Work>>& s,
            BufferPoolSender* bpSender);

bool objcpy(WorkBundle* d, const std::list<std::unique_ptr<C2Work>>& s,
            BufferPoolSender* bpSender) {
    return objcpy(d, s,
                  reinterpret_cast<::android::BufferPoolSender<BufferPoolTypes>*>(bpSender));
}

}  // namespace android::hardware::media::c2::V1_0::utils
