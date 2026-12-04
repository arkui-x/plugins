/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef PLUGIN_PASTEBOARD_MOCK_PASTEBOARD_FUSE_GETTER_CLIENT_H
#define PLUGIN_PASTEBOARD_MOCK_PASTEBOARD_FUSE_GETTER_CLIENT_H

#include <map>

#include "ipasteboard_fuse_getter.h"

namespace OHOS {
namespace MiscServices {
// stub implementation for cross-platform compilation only. The real routing
// (dispatch OnRead/OnStat/OnCancel to the provider matching recordId) lives in the
// OHOS-side services/zidl implementation; ArkUI-X does not support virtual-file
// on-demand reading yet. Providers are not wired here by design.
class PasteboardFuseGetterClient : public IPasteboardFuseGetter {
public:
    explicit PasteboardFuseGetterClient(const std::map<uint32_t, sptr<IPasteboardFuseGetter>> &providers) {}
    ~PasteboardFuseGetterClient() = default;
};
} // namespace MiscServices
} // namespace OHOS
#endif // PLUGIN_PASTEBOARD_MOCK_PASTEBOARD_FUSE_GETTER_CLIENT_H
