/*
 * Copyright (c) 2024 Huawei Device Co., Ltd.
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

#include "cache_manager.h"
#include "cache_file.h"
#include "cache_log.h"

#include <algorithm>

namespace OHOS::Plugin::CacheDownload {

namespace {
    /** Hard backstop to prevent infinite eviction loops. */
    constexpr size_t EVICTION_GUARD_LIMIT = 100000;
} // namespace

// ============================================================
// TaskOperationQueue
// ============================================================

std::pair<bool, std::shared_ptr<TaskOperationQueue::OpSlot>> TaskOperationQueue::Enqueue()
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto slot = std::make_shared<OpSlot>();
    bool isFirst = queue_.empty();
    slot->ready = isFirst; // first in queue proceeds immediately
    queue_.push_back(slot);
    return {isFirst, slot};
}

void TaskOperationQueue::NotifyNext()
{
    std::shared_ptr<OpSlot> next;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!queue_.empty()) {
            queue_.pop_front();
        }
        if (!queue_.empty()) {
            next = queue_.front();
        }
    }
    if (next) {
        // Set ready under the slot's own mutex so the waiter cannot miss the
        // wakeup (durable flag), matching the Rust NotifyCondition pattern.
        std::lock_guard<std::mutex> slotLock(next->mutex);
        next->ready = true;
        next->cv.notify_one();
    }
}

// ============================================================
// CacheManager
// ============================================================

CacheManager::CacheManager()
    : ramCache_(0), ramSpace_(DEFAULT_RAM_CACHE_SIZE),
      fileCache_(0), fileSpace_(DEFAULT_FILE_CACHE_SIZE)
{
}

CacheManager::~CacheManager() = default;

// ============================================================
// Cache size management
// ============================================================

void CacheManager::SetRamCacheSize(uint64_t size)
{
    std::lock_guard<std::mutex> lock(ramMutex_);
    ramSpace_.ChangeTotalSize(size);
    // Trigger eviction if needed
    EnsureRamSpace(0);
}

void CacheManager::SetFileCacheSize(uint64_t size)
{
    std::vector<std::string> evicted;
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        fileSpace_.ChangeTotalSize(size);
        ApplyFileSpace(0, evicted);
        if (size == 0) {
            // Invalidate every queued background write, including ones whose
            // task has no fileCache_ entry yet (write not yet started).
            writeEpochGlobal_++;
        }
    }
    // Remove evicted files from disk
    for (const auto& taskId : evicted) {
        RemoveFileWithQueue(taskId);
    }
}

uint64_t CacheManager::RamCacheSize() const
{
    return ramSpace_.TotalCapacity();
}

uint64_t CacheManager::FileCacheSize() const
{
    return fileSpace_.TotalCapacity();
}

// ============================================================
// Cache operations
// ============================================================

std::shared_ptr<RamCache> CacheManager::Fetch(const std::string& taskId)
{
    // 1. Check primary RAM cache
    {
        std::lock_guard<std::mutex> lock(ramMutex_);
        auto cached = ramCache_.Get(taskId);
        if (cached.has_value()) {
            CDLOG_DEBUG("Fetch RAM hit taskId=" CDLOG_FMT_PUBLIC_S, GetBriefTaskId(taskId).c_str());
            return *cached;
        }
    }

    // 2. Check backup RAM cache (being written to file)
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        auto it = backupRams_.find(taskId);
        if (it != backupRams_.end()) {
            CDLOG_DEBUG("Fetch backup RAM hit taskId=" CDLOG_FMT_PUBLIC_S, GetBriefTaskId(taskId).c_str());
            return it->second;
        }
    }

    // 3. Try to load from file cache
    CDLOG_DEBUG("Fetch file load taskId=" CDLOG_FMT_PUBLIC_S, GetBriefTaskId(taskId).c_str());
    return LoadRamFromFile(taskId);
}

bool CacheManager::Contains(const std::string& taskId) const
{
    // Check RAM
    {
        std::lock_guard<std::mutex> lock(ramMutex_);
        if (ramCache_.Contains(taskId)) {
            return true;
        }
    }

    // Check file
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        if (fileCache_.Contains(taskId) || backupRams_.count(taskId) > 0) {
            return true;
        }
    }

    return FileCache::Exists(taskId);
}

bool CacheManager::HasInRam(const std::string& taskId) const
{
    {
        std::lock_guard<std::mutex> lock(ramMutex_);
        if (ramCache_.Contains(taskId)) {
            return true;
        }
    }
    // Also check backupRams_ — during the background write-to-file window the
    // entry is moved out of ramCache_ into backupRams_, but the data is still
    // RAM-resident. Matches the Contains() semantics at cache_manager.cpp:160.
    // Independent scopes acquired sequentially (never both held), consistent
    // with Fetch()/Contains() and the native get_cache (manage.rs).
    {
        std::lock_guard<std::mutex> flock(fileMutex_);
        return backupRams_.count(taskId) > 0;
    }
}

void CacheManager::Remove(const std::string& taskId)
{
    // Remove from RAM
    {
        std::lock_guard<std::mutex> lock(ramMutex_);
        ramCache_.Remove(taskId);
    }

    // Remove from file and backup
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        fileCache_.Remove(taskId);
        backupRams_.erase(taskId);
        writeEpochs_[taskId]++;
        startupFileHashes_.erase(FileCache::HashKey(taskId));
    }

    // Fire-and-forget: remove from disk (queued)
    RemoveFileWithQueue(taskId);
}

std::unique_ptr<RamCache> CacheManager::CreateRamCache(const std::string& taskId, size_t sizeHint)
{
    return std::make_unique<RamCache>(taskId, ramSpace_, sizeHint);
}

void CacheManager::OnDownloadComplete(std::unique_ptr<RamCache> cache)
{
    if (!cache) {
        return;
    }

    CacheCompletedDownload(std::shared_ptr<RamCache>(std::move(cache)));
}

void CacheManager::CacheCompletedDownload(const std::shared_ptr<RamCache>& cache)
{
    if (!cache) {
        return;
    }

    const bool isCached = UpdateRamCache(cache);
    auto sharedCache = cache;
    CDLOG_INFO("OnDownloadComplete taskId=" CDLOG_FMT_PUBLIC_S " isCached=" CDLOG_FMT_D " delivered=backup "
        "size=" CDLOG_FMT_ZU,
        GetBriefTaskId(sharedCache->TaskId()).c_str(), isCached ? 1 : 0, sharedCache->Size());

    // Schedule background file write. Capture the invalidation epochs now so
    // the write can abort if the entry is evicted/removed before it starts.
    // Insert the backup RAM synchronously (same critical section as the epoch
    // capture): matches native manage.rs update_file_cache, which inserts
    // backup_rams before spawning the file write. This closes the delivery
    // race — NotifySuccess may trigger FetchBytes before the background
    // thread runs, and backup is the only index holding the data when
    // isCached is 0.
    uint64_t globalEpoch = 0;
    uint64_t taskEpoch = 0;
    std::string taskId = sharedCache->TaskId();
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        backupRams_[taskId] = sharedCache;
        globalEpoch = writeEpochGlobal_;
        auto it = writeEpochs_.find(taskId);
        taskEpoch = (it != writeEpochs_.end()) ? it->second : 0;
    }
    if (taskRunner_) {
        taskRunner_([this, taskId, sharedCache, globalEpoch, taskEpoch]() {
            WriteToFileInBackground(taskId, sharedCache, globalEpoch, taskEpoch);
        });
    }
}

std::unique_ptr<RamCache> CacheManager::ReadLocalFile(const std::string& taskId)
{
    return FileCache::ReadFromFile(taskId, ramSpace_);
}

// ============================================================
// Cache cleanup
// ============================================================

void CacheManager::ClearMemoryCache(const std::unordered_set<std::string>& runningTasks)
{
    std::vector<std::string> toRemove;

    {
        std::lock_guard<std::mutex> lock(ramMutex_);
        // Collect keys to remove (those not in runningTasks)
        ramCache_.ForEach([&](const std::string& key, const std::shared_ptr<RamCache>&) {
            if (runningTasks.find(key) == runningTasks.end()) {
                toRemove.push_back(key);
            }
        });
    }
    CDLOG_INFO("ClearMemoryCache entries=" CDLOG_FMT_ZU, toRemove.size());

    // Remove outside the ForEach lock to avoid deadlock
    for (const auto& key : toRemove) {
        std::lock_guard<std::mutex> lock(ramMutex_);
        ramCache_.Remove(key);
    }
}

void CacheManager::ClearFileCache(const std::unordered_set<std::string>& runningTasks)
{
    std::vector<std::string> toRemove;

    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        fileCache_.ForEach([&](const std::string& key, const uint64_t& size) {
            if (runningTasks.find(key) == runningTasks.end()) {
                toRemove.push_back(key);
            }
        });
    }
    CDLOG_INFO("ClearFileCache entries=" CDLOG_FMT_ZU, toRemove.size());

    for (const auto& taskId : toRemove) {
        {
            std::lock_guard<std::mutex> lock(fileMutex_);
            fileCache_.Remove(taskId);
            backupRams_.erase(taskId);
            writeEpochs_[taskId]++;
            startupFileHashes_.erase(FileCache::HashKey(taskId));
        }
        RemoveFileWithQueue(taskId);
    }
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        writeEpochGlobal_++;
    }
}

// ============================================================
// Index management
// ============================================================

void CacheManager::InitCacheDir(const std::string& cacheDir)
{
    FileCache::InitCacheDir(cacheDir);
}

void CacheManager::BuildCachedFilesIndex()
{
    auto files = FileCache::ListCachedFiles();

    // On restart, disk file names are sha256(url) hashes — we cannot reverse
    // them to URLs. Instead of putting hash keys into fileCache_ (which causes
    // double-hashing on eviction and double-counting with URL keys from lazy
    // loading), we only reserve space and record the hashes. Files are lazily
    // indexed by URL when LoadRamFromFile is called (FileCache::Exists(url)
    // correctly hashes the URL to find the file).
    std::lock_guard<std::mutex> lock(fileMutex_);
    for (const auto& [hash, fileSize] : files) {
        // Try to reserve space for this file.
        if (fileSpace_.ApplyCacheSize(fileSize)) {
            startupFileHashes_.insert(hash);
        } else {
            // Can't fit — delete the file from disk to stay within capacity.
            // Use RemoveFileByName because the hash is already the on-disk
            // file name; RemoveFile would re-hash it (double-hash bug).
            FileCache::RemoveFileByName(hash);
        }
    }
    CDLOG_INFO("BuildCachedFilesIndex files=" CDLOG_FMT_ZU, files.size());
}

// ============================================================
// Background task runner
// ============================================================

void CacheManager::SetTaskRunner(TaskRunner runner)
{
    taskRunner_ = std::move(runner);
}

// ============================================================
// Internal helpers
// ============================================================

bool CacheManager::EnsureRamSpace(uint64_t size)
{
    // ramMutex_ must be held by caller.
    if (size > MAX_CACHE_SIZE) {
        return false;
    }

    size_t guard = 0;
    size_t lastCount = SIZE_MAX;
    while (guard <= EVICTION_GUARD_LIMIT) {
        const uint64_t capacity = ramSpace_.TotalCapacity();
        const uint64_t used = ramSpace_.UsedCapacity();
        if (used <= capacity && size <= capacity - used) {
            return true;
        }
        // Try to evict the LRU entry from RAM. Entries are evicted from the
        // LRU index regardless of external/backup references, matching the
        // native apply_cache pop loop (manage.rs apply_cache).
        std::string oldestKey;
        size_t count = 0;
        ramCache_.ForEach([&](const std::string& key, const std::shared_ptr<RamCache>&) {
            oldestKey = key; // Last item in ForEach is the least-recently-used
            count++;
        });

        if (count == 0 || oldestKey.empty()) {
            return false; // Nothing to evict
        }
        if (count >= lastCount) {
            return false;
        }
        lastCount = count;
        ramCache_.Remove(oldestKey);
        CDLOG_WARN("EnsureRamSpace evict key=" CDLOG_FMT_PUBLIC_S, GetBriefTaskId(oldestKey).c_str());
        ++guard;
    }
    return false;
}

bool CacheManager::ApplyFileSpace(uint64_t size, std::vector<std::string>& evictedTasks)
{
    // fileMutex_ must be held by caller
    if (size > MAX_CACHE_SIZE) {
        return false;
    }

    size_t guard = 0;
    while (guard <= EVICTION_GUARD_LIMIT) {
        if (fileSpace_.ApplyCacheSize(size)) {
            return true;
        }
        // Try to evict the LRU entry from file cache
        std::string oldestKey;
        fileCache_.ForEach([&](const std::string& key, const uint64_t&) {
            oldestKey = key;
        });

        if (oldestKey.empty()) {
            return false; // Nothing to evict
        }

        uint64_t evictedSize = 0;
        auto val = fileCache_.Get(oldestKey);
        if (val.has_value()) {
            evictedSize = *val;
        }
        fileCache_.Remove(oldestKey);
        fileSpace_.Release(evictedSize);
        // Invalidate the queued background write so the file index cannot be
        // resurrected after eviction. The backup RAM is deliberately kept:
        // eviction only affects the file index and the on-disk file (native
        // try_apply_size pops files only), and data already delivered through
        // backup must stay readable.
        writeEpochs_[oldestKey]++;
        startupFileHashes_.erase(FileCache::HashKey(oldestKey));
        evictedTasks.push_back(oldestKey);
        CDLOG_WARN("ApplyFileSpace evict key=" CDLOG_FMT_PUBLIC_S, GetBriefTaskId(oldestKey).c_str());
        ++guard;
    }
    return false;
}

bool CacheManager::UpdateRamCache(const std::shared_ptr<RamCache>& cache)
{
    std::lock_guard<std::mutex> lock(ramMutex_);
    // A forced update must not leave an older response in the RAM index.
    ramCache_.Remove(cache->TaskId());
    if (cache->Size() > ramSpace_.TotalCapacity() || cache->Size() > MAX_CACHE_SIZE) {
        return false;
    }
    // Only RamCache reserves bytes and releases them in its destructor. The
    // manager can evict LRU entries to make room, but must not reserve again.
    if (!cache->FinishWrite() &&
        (!EnsureRamSpace(cache->Size()) || !cache->FinishWrite())) {
        return false;
    }
    if (!EnsureRamSpace(0)) {
        return false;
    }
    ramCache_.Put(cache->TaskId(), cache);
    return true;
}

void CacheManager::WriteToFileInBackground(const std::string& taskId,
    std::shared_ptr<RamCache> cache,
    uint64_t globalEpoch, uint64_t taskEpoch)
{
    // 1. Check if we need to evict from file cache
    std::vector<std::string> evictedBefore;
    {
        std::lock_guard<std::mutex> lock(fileMutex_);

        // Abort if the entry was invalidated (evicted/removed/cleared) after
        // this write was queued — writing it now would resurrect a cache entry
        // the caller already cleared.
        auto epochIt = writeEpochs_.find(taskId);
        uint64_t curTaskEpoch = (epochIt != writeEpochs_.end()) ? epochIt->second : 0;
        if (globalEpoch != writeEpochGlobal_ || taskEpoch != curTaskEpoch) {
            CDLOG_WARN("WriteToFileInBackground aborted (epoch changed) taskId=" CDLOG_FMT_PUBLIC_S,
                GetBriefTaskId(taskId).c_str());
            // The entry was invalidated (evicted/removed/cleared) after this
            // write was queued, so the file index must not be resurrected.
            // The backup this generation inserted in OnDownloadComplete has no
            // later cleanup path (the normal one runs only when the write
            // completes — native manage.rs update_file_cache spawns
            // unconditionally and cleans up at the end), so drop it here.
            // Identity guard: only erase when the map still holds this
            // generation's cache — a re-download may have replaced it with a
            // newer backup, and Remove/ClearFileCache already erased theirs.
            auto backupIt = backupRams_.find(taskId);
            if (backupIt != backupRams_.end() && backupIt->second == cache) {
                backupRams_.erase(backupIt);
            }
            return;
        }

        // Remove any existing file cache entry for this task
        auto existing = fileCache_.Get(taskId);
        if (existing.has_value()) {
            fileSpace_.Release(*existing);
        }
        fileCache_.Remove(taskId);

        // Try to allocate space for the new file, evicting LRU entries if needed.
        // (ApplyFileSpace handles eviction + allocation; no spurious Release.)
        ApplyFileSpace(cache->Size(), evictedBefore);

        // Register the file cache entry
        fileCache_.Put(taskId, cache->Size());

        // Store backup RAM reference while writing. Insert only if absent —
        // OnDownloadComplete already inserted the freshly downloaded cache;
        // overwriting here would let a stale re-download for the same taskId
        // clobber the data being delivered through the existing backup.
        if (backupRams_.find(taskId) == backupRams_.end()) {
            backupRams_[taskId] = cache;
        }
    }

    // Remove evicted files from disk (outside the fileMutex_ to avoid deadlock
    // with the per-task operation queue).
    for (const auto& evictedId : evictedBefore) {
        RemoveFileWithQueue(evictedId);
    }

    // 2. Serialized file write (wait for prior operations on this task)
    EnqueueAndWaitForFileOp(taskId);

    // 3. Perform the actual file write
    FileCache::WriteToFile(taskId, cache->Data(), cache->Size());
    CDLOG_INFO("WriteToFileInBackground write taskId=" CDLOG_FMT_PUBLIC_S " size=" CDLOG_FMT_ZU,
        GetBriefTaskId(taskId).c_str(), cache->Size());

    // 4. Signal next operation
    SignalNextFileOp(taskId);

    // 5. Clean up backup RAM reference. Identity-guarded: a concurrent
    // re-download for the same URL may have installed a newer backup in
    // OnDownloadComplete; erasing unconditionally by key would punch a
    // transient hole into that newer generation's delivery window.
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        auto backupIt = backupRams_.find(taskId);
        if (backupIt != backupRams_.end() && backupIt->second == cache) {
            backupRams_.erase(backupIt);
        }
    }
}

std::shared_ptr<RamCache> CacheManager::FinalizeLoadedRam(const std::string& taskId,
                                                          std::unique_ptr<RamCache> ramCache)
{
    if (ramCache) {
        auto shared = std::shared_ptr<RamCache>(std::move(ramCache));
        const bool inRam = UpdateRamCache(shared);
        // The payload could not be admitted to RAM (quota full): it is returned
        // to this caller but not retained. Deliberately do NOT remember the
        // task as "already loaded" — a later Fetch must be able to read the
        // file again instead of being answered with an empty result forever.
        CDLOG_INFO("LoadRamFromFile success taskId=" CDLOG_FMT_PUBLIC_S " inRam=" CDLOG_FMT_D,
            GetBriefTaskId(taskId).c_str(), inRam ? 1 : 0);
        return shared;
    }

    // Read failed: drop the file cache entry so Contains() stays consistent and
    // a future Fetch can retry instead of being permanently poisoned.
    {
        std::lock_guard<std::mutex> flock(fileMutex_);
        fileCache_.Remove(taskId);
    }
    CDLOG_ERROR("LoadRamFromFile failed taskId=" CDLOG_FMT_PUBLIC_S, GetBriefTaskId(taskId).c_str());
    return nullptr;
}

CacheManager::FileLoadAction CacheManager::PrepareFileForLoad(
    const std::string& taskId,
    std::vector<std::string>& evictedOnPopulate,
    std::shared_ptr<RamCache>& backupRam)
{
    std::lock_guard<std::mutex> lock(fileMutex_);

    // Check backup rams first (file write in progress)
    auto it = backupRams_.find(taskId);
    if (it != backupRams_.end()) {
        backupRam = it->second;
        return FileLoadAction::kReturnBackup;
    }

    if (!fileCache_.Contains(taskId)) {
        // File may exist on disk but not in the in-memory index (after
        // restart, BuildCachedFilesIndex reserves space without creating
        // fileCache_ entries — files are lazily indexed here by URL).
        if (!FileCache::Exists(taskId)) {
            return FileLoadAction::kSkip;
        }
        uint64_t fileSize = FileCache::FileSize(taskId);
        std::string hash = FileCache::HashKey(taskId);
        if (startupFileHashes_.count(hash) > 0) {
            // Space was already reserved at startup — just index by URL,
            // don't double-reserve.
            startupFileHashes_.erase(hash);
        } else {
            // New file (or missed startup index) — reserve space.
            if (!ApplyFileSpace(fileSize, evictedOnPopulate)) {
                return FileLoadAction::kSkip;
            }
        }
        fileCache_.Put(taskId, fileSize);
    }

    return FileLoadAction::kContinue;
}

void CacheManager::EnqueueAndWaitForFileOp(const std::string& taskId)
{
    // Serialized file read: enqueue and wait for prior operations.
    auto enq = [&]() -> std::pair<bool, std::shared_ptr<TaskOperationQueue::OpSlot>> {
        std::lock_guard<std::mutex> lock(opMutex_);
        auto& q = taskOps_[taskId];
        if (!q) {
            q = std::make_shared<TaskOperationQueue>();
        }
        return q->Enqueue();
    }();
    if (!enq.first) {
        std::shared_ptr<TaskOperationQueue::OpSlot> slot = enq.second;
        std::unique_lock<std::mutex> waitLock(slot->mutex);
        slot->cv.wait(waitLock, [&slot] { return slot->ready; });
    }
}

void CacheManager::SignalNextFileOp(const std::string& taskId)
{
    std::lock_guard<std::mutex> lock(opMutex_);
    auto it = taskOps_.find(taskId);
    if (it != taskOps_.end()) {
        it->second->NotifyNext();
    }
}

std::shared_ptr<RamCache> CacheManager::LoadRamFromFile(const std::string& taskId)
{
    std::vector<std::string> evictedOnPopulate;
    std::shared_ptr<RamCache> backupRam;
    auto action = PrepareFileForLoad(taskId, evictedOnPopulate, backupRam);
    if (action == FileLoadAction::kReturnBackup) {
        return backupRam;
    }
    if (action == FileLoadAction::kSkip) {
        return nullptr;
    }

    // Remove evicted files from disk (outside fileMutex_ to avoid deadlock
    // with the per-task operation queue).
    for (const auto& evictedId : evictedOnPopulate) {
        RemoveFileWithQueue(evictedId);
    }

    EnqueueAndWaitForFileOp(taskId);
    auto ramCache = FileCache::ReadFromFile(taskId, ramSpace_);
    SignalNextFileOp(taskId);

    return FinalizeLoadedRam(taskId, std::move(ramCache));
}

void CacheManager::RemoveFileWithQueue(const std::string& taskId)
{
    EnqueueAndWaitForFileOp(taskId);

    FileCache::RemoveFile(taskId);

    SignalNextFileOp(taskId);
}

} // namespace OHOS::Plugin::CacheDownload
