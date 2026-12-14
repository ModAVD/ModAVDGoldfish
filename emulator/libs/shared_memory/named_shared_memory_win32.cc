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

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "android/base/win32_unicode_string.h"
#include "goldfish/memory/named_shared_memory.h"

namespace goldfish::memory {

namespace {

// The classic emulator's Windows readers open `SHM_<handle>`, where <handle>
// is `videmulator<port>`.
constexpr std::string_view kObjectPrefix = "SHM_";

absl::Status Win32Error(const std::string& what, DWORD error) {
    return absl::InternalError(absl::StrCat(what, ": Win32 error ", error));
}

}  // namespace

std::string NamedSharedMemory::ObjectName() const {
    return absl::StrCat(kObjectPrefix, name_);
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
    std::swap(handle_, other.handle_);
    std::swap(name_, other.name_);
    std::swap(size_, other.size_);
    std::swap(address_, other.address_);
}

bool NamedSharedMemory::IsOpen() const {
    return handle_ != nullptr;
}

absl::Status NamedSharedMemory::Create() {
    if (IsOpen()) {
        return absl::AlreadyExistsError("Named shared memory is already open");
    }
    const std::string object_name = ObjectName();
    const android::base::Win32UnicodeString wide_name(object_name.c_str());
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                       static_cast<DWORD>(size_ >> 32),
                                       static_cast<DWORD>(size_ & 0xFFFFFFFFu), wide_name.c_str());
    if (handle == nullptr) {
        return Win32Error(absl::StrCat("Failed to create named shared memory '", object_name, "'"),
                          GetLastError());
    }
    // CreateFileMappingW succeeds even when it attached to an object created
    // earlier, whose size is fixed by that first creator. Capture the hint
    // before MapViewOfFile overwrites the last error.
    const DWORD create_error = GetLastError();
    // Returns nullptr if an existing region with this name is smaller than
    // size_. A larger existing region is fine: we map only the prefix we need.
    void* address = MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, size_);
    if (address == nullptr) {
        const DWORD error = GetLastError();
        CloseHandle(handle);
        if (create_error == ERROR_ALREADY_EXISTS) {
            // Never treat the old, smaller object as the new region: report it
            // as a failure so the caller can retry once readers have reopened.
            return absl::OutOfRangeError(
                    absl::StrCat("Named shared memory '", object_name,
                                 "' already exists but is smaller than ", size_,
                                 " bytes (Win32 error ", error, ")"));
        }
        return Win32Error(absl::StrCat("Failed to map named shared memory '", object_name, "' (",
                                       size_, " bytes)"),
                          error);
    }
    handle_ = handle;
    address_ = address;
    return absl::OkStatus();
}

absl::Status NamedSharedMemory::Open(AccessMode access) {
    if (IsOpen()) {
        return absl::AlreadyExistsError("Named shared memory is already open");
    }
    const std::string object_name = ObjectName();
    const android::base::Win32UnicodeString wide_name(object_name.c_str());
    const DWORD desired_access =
            access == AccessMode::kReadOnly ? FILE_MAP_READ : FILE_MAP_ALL_ACCESS;
    HANDLE handle = OpenFileMappingW(desired_access, FALSE, wide_name.c_str());
    if (handle == nullptr) {
        return Win32Error(absl::StrCat("Failed to open named shared memory '", object_name, "'"),
                          GetLastError());
    }
    void* address = MapViewOfFile(handle, desired_access, 0, 0, size_);
    if (address == nullptr) {
        const DWORD error = GetLastError();
        CloseHandle(handle);
        return Win32Error(absl::StrCat("Failed to map named shared memory '", object_name, "' (",
                                       size_, " bytes)"),
                          error);
    }
    handle_ = handle;
    address_ = address;
    return absl::OkStatus();
}

void NamedSharedMemory::Close() {
    if (address_ != nullptr) {
        UnmapViewOfFile(address_);
        address_ = nullptr;
    }
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
}

}  // namespace goldfish::memory
