#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <thread>

namespace replay {

struct RenameFileResult {
    bool success = false;
    bool usedHardLinkFallback = false;
    bool cleanupPending = false; // true if hard-link saved the file while source .part stayed locked
    int attempts = 0;
    uint32_t waitedMs = 0;
    DWORD lastError = 0;
};

inline bool isTransientWin32RenameLockError(DWORD err) noexcept {
    return err == ERROR_SHARING_VIOLATION   // 32: another handle open without FILE_SHARE_DELETE
        || err == ERROR_LOCK_VIOLATION      // 33: byte-range lock held by another process
        || err == ERROR_ACCESS_DENIED;      // 5: transient antivirus / pending-delete state
}

// Atomically promotes a finished "*.mp4.part" export to its final "*.mp4" path on Windows.
// Retries MoveFileExW with bounded backoff when external scanners (Windows Defender, Search Indexer,
// Explorer, Everything) transiently hold a handle on the newly closed file (errors 32 / 33 / 5).
// If the lock outlives the retry budget on NTFS, falls back to CreateHardLinkW so the finished replay
// is still preserved intact instead of being discarded.
inline RenameFileResult renameExportedFileWin32(
    const std::filesystem::path& srcPart,
    const std::filesystem::path& dstFinal,
    int maxWaitMs = 5000,
    bool allowHardLinkFallback = true
) {
    RenameFileResult out{};
    const auto start = std::chrono::steady_clock::now();
    static constexpr int kBackoffMs[] = {15, 25, 40, 60, 100, 150, 200, 250};
    constexpr int kNumBackoffs = static_cast<int>(sizeof(kBackoffMs) / sizeof(kBackoffMs[0]));

    while (true) {
        ++out.attempts;
        if (MoveFileExW(srcPart.c_str(), dstFinal.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            out.success = true;
            out.waitedMs = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
            return out;
        }

        const DWORD err = GetLastError();
        out.lastError = err;
        if (!isTransientWin32RenameLockError(err)) {
            out.waitedMs = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
            return out;
        }

        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (maxWaitMs <= 0 || elapsedMs >= maxWaitMs) {
            out.waitedMs = static_cast<uint32_t>(std::max<int64_t>(0, elapsedMs));
            break;
        }

        const int delayIdx = std::min(out.attempts - 1, kNumBackoffs - 1);
        const int remainingMs = static_cast<int>(maxWaitMs - elapsedMs);
        const int sleepMs = std::min(kBackoffMs[delayIdx], std::max(1, remainingMs));
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
    }

    // All MoveFileExW retries hit a transient sharing/lock error (32/33/5).
    // On NTFS, CreateHardLinkW does not require DELETE access on srcPart, so it can publish the
    // finalized MP4 immediately with zero copy even while a read-only scanner still holds srcPart.
    if (allowHardLinkFallback && isTransientWin32RenameLockError(out.lastError)) {
        if (CreateHardLinkW(dstFinal.c_str(), srcPart.c_str(), nullptr)) {
            out.success = true;
            out.usedHardLinkFallback = true;
            bool deletedSrc = false;
            for (int i = 0; i < 3; ++i) {
                if (DeleteFileW(srcPart.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) {
                    deletedSrc = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            out.cleanupPending = !deletedSrc;
            out.waitedMs = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
            return out;
        }
    }

    out.waitedMs = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    return out;
}

} // namespace replay

#endif // _WIN32
