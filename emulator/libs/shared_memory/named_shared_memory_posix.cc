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

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "goldfish/memory/named_shared_memory.h"

namespace goldfish::memory {

std::string NamedSharedMemory::ObjectName() const {
    // POSIX shm names start with a slash and live in the shm filesystem
    // (e.g. /dev/shm on Linux).
    return absl::StrCat("/", name_);
}

NamedSharedMemory::NamedSharedMemory(std::string_view name, size_t size)
        : name_(name), size_(size) {}

NamedSharedMemory::~NamedSharedMemory() {
    Close();
}

NamedSharedMemory::NamedSharedMemory(NamedSharedMemory&& other) noexcept
        : NamedSharedMemory("", 0) {
    Swap(other);
}

NamedSharedMemory& NamedSharedMemory::operator=(NamedSharedMemory&& other) noexcept {
    NamedSharedMemory(std::move(other)).Swap(*this);
    return *this;
}

void NamedSharedMemory::Swap(NamedSharedMemory& other) noexcept {
    std::swap(fd_, other.fd_);
    std::swap(owner_, other.owner_);
    std::swap(name_, other.name_);
    std::swap(size_, other.size_);
    std::swap(address_, other.address_);
}

bool NamedSharedMemory::IsOpen() const {
    return fd_ != -1;
}

absl::Status NamedSharedMemory::Create() {
    if (IsOpen()) {
        return absl::AlreadyExistsError("Named shared memory is already open");
    }
    const std::string object_name = ObjectName();
    int fd = shm_open(object_name.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        return absl::ErrnoToStatus(errno, absl::StrCat("Failed to create '", object_name, "'"));
    }
    struct stat status = {};
    if (fstat(fd, &status) != 0) {
        const int error = errno;
        ::close(fd);
        return absl::ErrnoToStatus(error, absl::StrCat("Failed to stat '", object_name, "'"));
    }
    // Only grow: an existing region may still be mapped by a reader.
    if (static_cast<size_t>(status.st_size) < size_ && ftruncate(fd, size_) != 0) {
        const int error = errno;
        ::close(fd);
        return absl::ErrnoToStatus(error, absl::StrCat("Failed to resize '", object_name, "'"));
    }
    void* address = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (address == MAP_FAILED) {
        const int error = errno;
        ::close(fd);
        return absl::ErrnoToStatus(error, absl::StrCat("Failed to map '", object_name, "'"));
    }
    fd_ = fd;
    owner_ = true;
    address_ = address;
    return absl::OkStatus();
}

absl::Status NamedSharedMemory::Open(AccessMode access) {
    if (IsOpen()) {
        return absl::AlreadyExistsError("Named shared memory is already open");
    }
    const std::string object_name = ObjectName();
    const int flags = access == AccessMode::kReadOnly ? O_RDONLY : O_RDWR;
    int fd = shm_open(object_name.c_str(), flags, 0);
    if (fd < 0) {
        return absl::ErrnoToStatus(errno, absl::StrCat("Failed to open '", object_name, "'"));
    }
    struct stat status = {};
    if (fstat(fd, &status) != 0) {
        const int error = errno;
        ::close(fd);
        return absl::ErrnoToStatus(error, absl::StrCat("Failed to stat '", object_name, "'"));
    }
    if (static_cast<size_t>(status.st_size) < size_) {
        ::close(fd);
        return absl::OutOfRangeError(absl::StrCat("'", object_name, "' is ", status.st_size,
                                                  " bytes, expected at least ", size_));
    }
    const int prot = access == AccessMode::kReadOnly ? PROT_READ : (PROT_READ | PROT_WRITE);
    void* address = mmap(nullptr, size_, prot, MAP_SHARED, fd, 0);
    if (address == MAP_FAILED) {
        const int error = errno;
        ::close(fd);
        return absl::ErrnoToStatus(error, absl::StrCat("Failed to map '", object_name, "'"));
    }
    fd_ = fd;
    owner_ = false;
    address_ = address;
    return absl::OkStatus();
}

void NamedSharedMemory::Close() {
    if (address_ != nullptr) {
        munmap(address_, size_);
        address_ = nullptr;
    }
    if (fd_ != -1) {
        ::close(fd_);
        fd_ = -1;
    }
    if (owner_) {
        shm_unlink(ObjectName().c_str());
        owner_ = false;
    }
}

}  // namespace goldfish::memory
