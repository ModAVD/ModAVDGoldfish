// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "absl/status/status.h"

namespace goldfish::memory {

/**
 * @brief A named shared memory region that other processes can open by name.
 *
 * Unlike `SharedMemory`, which memory-maps a file at a given path, this class
 * creates the platform's named shared memory object:
 *
 * - Win32: a named file mapping. The kernel object name is `SHM_<name>`, which
 *   is the name the classic emulator's readers (`videmulator<port>`) open.
 * - POSIX: the `shm_open` object `/<name>`.
 *
 * The creator maps the region read-write. Readers open it read-only by name
 * and must know the expected size up front, like the classic emulator's
 * consumers.
 *
 * Thread Safety: creating and opening objects is thread-safe. Accessing the
 * mapped bytes is subject to normal race conditions and requires
 * synchronization (e.g. a seqlock) between processes.
 *
 * Resource Management: the underlying platform object lives as long as at
 * least one process holds it open. Closing a creator's handle does not destroy
 * it while a reader still has it open.
 */
class NamedSharedMemory {
  public:
    /// @brief Access mode for a reader.
    enum class AccessMode : std::uint8_t {
        kReadOnly,  ///< Read-only access.
        kReadWrite  ///< Read-write access.
    };

    /**
     * @brief Constructs a NamedSharedMemory object.
     *
     * @param name Logical region name, without any platform prefix (e.g.
     *        `videmulator5554`).
     * @param size Number of bytes this object maps.
     */
    NamedSharedMemory(std::string_view name, size_t size);

    ~NamedSharedMemory();

    NamedSharedMemory(NamedSharedMemory&& other) noexcept;
    NamedSharedMemory& operator=(NamedSharedMemory&& other) noexcept;

    NamedSharedMemory(const NamedSharedMemory&) = delete;
    NamedSharedMemory& operator=(const NamedSharedMemory&) = delete;

    /**
     * @brief Creates the region, or attaches to an existing same-named region.
     *
     * Succeeds if a region with this name already exists and is at least
     * `Size()` bytes (for example one left behind by a crashed emulator, or one
     * still held by a reader). Fails if the existing region is smaller.
     *
     * @return Ok on success, or an error describing the platform failure.
     */
    absl::Status Create();

    /**
     * @brief Opens an existing region by name.
     *
     * @param access Read-only for consumers, read-write if the region was
     *        created read-write.
     * @return Ok on success, or an error describing the platform failure.
     */
    absl::Status Open(AccessMode access);

    /// @brief True once Create() or Open() succeeded and the region is mapped.
    bool IsOpen() const;

    /// @brief Unmaps the region and closes the platform handle.
    void Close();

    /// @return Pointer to the mapped memory, or nullptr when not open.
    void* Get() const { return address_; }

    /// @return Number of mapped bytes.
    size_t Size() const { return size_; }

    /// @return The logical name passed to the constructor.
    const std::string& Name() const { return name_; }

    /// @return The platform object name (`SHM_<name>` on Win32, `/<name>` on
    ///         POSIX).
    std::string ObjectName() const;

  private:
    void Swap(NamedSharedMemory& other) noexcept;

#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
    bool owner_ = false;
#endif
    std::string name_;
    size_t size_ = 0;
    void* address_ = nullptr;
};

}  // namespace goldfish::memory
