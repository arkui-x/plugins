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

#include "pasteboard_virtual_entry.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <type_traits>

#include "securec.h"

namespace OHOS {
namespace MiscServices {

namespace {

// Reserve hint cap: childCount comes from untrusted input, a full-size reserve would
// amplify a small blob into a huge transient allocation before children are validated.
constexpr uint32_t RESERVE_HINT = 16;

template <typename T>
void WritePod(std::vector<uint8_t> &buf, T val)
{
    static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");
    buf.insert(buf.end(), reinterpret_cast<const uint8_t *>(&val),
        reinterpret_cast<const uint8_t *>(&val) + sizeof(T));
}

template <typename T>
bool ReadPod(const std::vector<uint8_t> &buf, size_t &offset, T &val)
{
    static_assert(std::is_trivially_copyable_v<T>, "T must be trivially copyable");
    if (offset > buf.size() || buf.size() - offset < sizeof(T)) {
        return false;
    }
    if (memcpy_s(&val, sizeof(val), buf.data() + offset, sizeof(T)) != EOK) {
        return false;
    }
    offset += sizeof(T);
    return true;
}

void WriteString(std::vector<uint8_t> &buf, const std::string &str)
{
    WritePod<uint32_t>(buf, static_cast<uint32_t>(str.size()));
    buf.insert(buf.end(), str.begin(), str.end());
}

void SerializeNode(std::vector<uint8_t> &buf, const FuseNode &node)
{
    WriteString(buf, node.id);
    WriteString(buf, node.name);
    WritePod(buf, node.type);
    WritePod(buf, node.size);
    WritePod(buf, node.modifyTime);
    WritePod<uint32_t>(buf, static_cast<uint32_t>(node.children.size()));
    for (const auto &child : node.children) {
        SerializeNode(buf, child);
    }
}

// The length prefix is attacker-controlled, so bounds are checked by subtraction to
// avoid size_t wraparound on 32-bit platforms.
bool ReadString(const std::vector<uint8_t> &buf, size_t &offset, std::string &val)
{
    uint32_t len = 0;
    if (!ReadPod(buf, offset, len)) {
        return false;
    }
    if (len > buf.size() - offset) {
        return false;
    }
    val.assign(reinterpret_cast<const char *>(buf.data() + offset), len);
    offset += len;
    return true;
}

bool DeserializeNode(const std::vector<uint8_t> &buf, size_t &offset,
    FuseNode &node, uint32_t depth, uint32_t &count)
{
    if (depth > MAX_VIRTUAL_FILE_DEPTH || count >= MAX_VIRTUAL_FILE_COUNT) {
        return false;
    }
    ++count;
    if (!ReadString(buf, offset, node.id) || !ReadString(buf, offset, node.name) ||
        !ReadPod(buf, offset, node.type) || !ReadPod(buf, offset, node.size) ||
        !ReadPod(buf, offset, node.modifyTime)) {
        return false;
    }
    if (node.type != 0 && node.type != 1) {
        return false;
    }
    if (!IsValidFileName(node.name)) {
        return false;
    }
    if (!node.id.empty() && !IsValidFileId(node.id)) {
        return false;
    }
    if (node.type == 0 && (node.id.empty() || node.size < 0)) {
        return false;
    }
    uint32_t childCount = 0;
    if (!ReadPod(buf, offset, childCount)) {
        return false;
    }
    if (childCount > MAX_VIRTUAL_FILE_COUNT - count) {
        return false;
    }
    node.children.reserve(std::min(childCount, RESERVE_HINT));
    for (uint32_t i = 0; i < childCount; ++i) {
        FuseNode child;
        if (!DeserializeNode(buf, offset, child, depth + 1, count)) {
            return false;
        }
        node.children.emplace_back(std::move(child));
    }
    return true;
}

// Mirrors the NAPI input-parse boundary semantics: depth > MAX_VIRTUAL_FILE_DEPTH
// and count >= MAX_VIRTUAL_FILE_COUNT are rejected at node entry (the root enters
// at depth 0 and is node 1); the name is checked on every node, the id on file
// nodes only; a file node may keep size = -1 (unknown until onStat runs).
// File ids must be unique across the whole tree (content callbacks carry id
// only); names must be unique among the children of one directory (FUSE
// resolves names per level). First error in DFS order wins.
VirtualTreeError ValidateNodeTree(const FuseNode &node, uint32_t depth, uint32_t &count,
    std::set<std::string> &fileIds)
{
    if (depth > MAX_VIRTUAL_FILE_DEPTH) {
        return VirtualTreeError::DEPTH;
    }
    if (count >= MAX_VIRTUAL_FILE_COUNT) {
        return VirtualTreeError::COUNT;
    }
    ++count;
    if (!IsValidFileName(node.name)) {
        return VirtualTreeError::FILE_NAME;
    }
    if (node.IsFile()) {
        if (!IsValidFileId(node.id)) {
            return VirtualTreeError::FILE_ID;
        }
        if (!fileIds.insert(node.id).second) {
            return VirtualTreeError::FILE_ID_DUP;
        }
    }
    std::set<std::string> childNames;
    for (const auto &child : node.children) {
        if (!childNames.insert(child.name).second) {
            return VirtualTreeError::FILE_NAME_DUP;
        }
        auto error = ValidateNodeTree(child, depth + 1, count, fileIds);
        if (error != VirtualTreeError::NONE) {
            return error;
        }
    }
    return VirtualTreeError::NONE;
}

} // namespace

VirtualTreeError ValidateVirtualFileTree(const FuseNode &root)
{
    uint32_t count = 0;
    std::set<std::string> fileIds;
    return ValidateNodeTree(root, 0, count, fileIds);
}

std::vector<uint8_t> SerializeTree(const FuseNode &root)
{
    std::vector<uint8_t> buf;
    SerializeNode(buf, root);
    return buf;
}

std::shared_ptr<FuseNode> DeserializeTree(const std::vector<uint8_t> &blob)
{
    if (blob.empty()) {
        return nullptr;
    }
    auto node = std::make_shared<FuseNode>();
    size_t offset = 0;
    uint32_t count = 0;
    if (!DeserializeNode(blob, offset, *node, 0, count) || offset != blob.size()) {
        return nullptr;
    }
    return node;
}

} // namespace MiscServices
} // namespace OHOS
