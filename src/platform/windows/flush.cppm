module durability;
import std;
import win32;
import constants;
import utility;
import winapi;

namespace durability {
auto inspect(const std::filesystem::path& path) -> file_stamp {
    std::error_code ec;
    const auto type = std::filesystem::status(path, ec);
    if (!std::filesystem::is_regular_file(type))
        return {.directory = std::filesystem::is_directory(type)};
    const auto size = std::filesystem::file_size(path, ec);
    if (ec)
        return {};
    const auto time = std::filesystem::last_write_time(path, ec);
    return {.size = size, .modified = time.time_since_epoch().count(), .regular = !ec};
}
auto is_executable(const std::filesystem::path& path) -> bool {
    auto stream = winapi::path(path);
    stream += L":executable";
    winapi::handle file{::CreateFileW(stream.c_str(), win32::generic_read, win32::file_share_read | win32::file_share_write | win32::file_share_delete, nullptr,
                                      win32::open_existing, 0, nullptr)};
    if (file.value == win32::invalid_handle_value) {
        auto error = ::GetLastError();
        if (error == win32::error_file_not_found)
            return false;
        winapi::fail("read executable metadata", error);
    }
    char value = 0;
    DWORD count = 0;
    if (!::ReadFile(file.value, &value, 1, &count, nullptr))
        winapi::fail("read executable metadata");
    return count == 1 && value == '1';
}
void set_executable(const std::filesystem::path& path, bool executable) {
    auto stream = winapi::path(path);
    stream += L":executable";
    if (!executable) {
        if (!::DeleteFileW(stream.c_str()) && ::GetLastError() != win32::error_file_not_found)
            winapi::fail("clear executable metadata");
        return;
    }
    winapi::handle file{::CreateFileW(stream.c_str(), win32::generic_write, win32::file_share_read | win32::file_share_write | win32::file_share_delete,
                                      nullptr, win32::create_always, win32::file_flag_write_through, nullptr)};
    if (file.value == win32::invalid_handle_value)
        winapi::fail("create executable metadata");
    DWORD count = 0;
    if (!::WriteFile(file.value, "1", 1, &count, nullptr) || count != 1)
        winapi::fail("write executable metadata");
    if (!::FlushFileBuffers(file.value))
        winapi::fail("flush executable metadata");
}
namespace {
auto open(const std::filesystem::path& path, DWORD access, DWORD disposition = win32::open_existing) -> winapi::handle {
    winapi::handle file{::CreateFileW(winapi::path(path).c_str(), access, win32::file_share_read | win32::file_share_write | win32::file_share_delete, nullptr,
                                      disposition, win32::file_attribute_normal | win32::file_flag_write_through, nullptr)};
    if (file.value == win32::invalid_handle_value)
        winapi::fail("open durable file");
    return file;
}
void flush(HANDLE file) {
    if (!::FlushFileBuffers(file))
        winapi::fail("FlushFileBuffers");
}
void write(HANDLE file, std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
        DWORD count = 0;
        if (!::WriteFile(file, bytes.data(), static_cast<DWORD>(std::min<std::size_t>(bytes.size(), win32::maxdword)), &count, nullptr))
            winapi::fail("WriteFile durable data");
        if (!count)
            throw std::runtime_error("expected a durable write to make progress");
        bytes = bytes.subspan(count);
    }
}
}
auto try_clone_file(const std::filesystem::path& source, const std::filesystem::path& destination) -> bool {
    auto input = open(source, win32::generic_read);
    const auto path = winapi::path(destination);
    std::wstring volume(32768, L'\0');
    DWORD sectors = 0, sector_size = 0, free_clusters = 0, clusters = 0;
    if (!::GetVolumePathNameW(winapi::path(destination.parent_path()).c_str(), volume.data(), static_cast<DWORD>(volume.size())) ||
        !::GetDiskFreeSpaceW(volume.c_str(), &sectors, &sector_size, &free_clusters, &clusters) || !sectors || !sector_size)
        return false;
    const auto cluster = LONGLONG{sectors} * sector_size;
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(input.value, &size))
        winapi::fail("read clone source size");
    const auto aligned = size.QuadPart / cluster * cluster;
    if (!aligned)
        return false;

    auto output = open(destination, win32::generic_write, win32::create_new);
    try {
        if (!::SetFilePointerEx(output.value, size, nullptr, win32::file_begin) || !::SetEndOfFile(output.value))
            winapi::fail("size clone destination");
        const auto batch = ((1ll << 32) - 1) / cluster * cluster;
        for (LONGLONG offset = 0; offset < aligned;) {
            DUPLICATE_EXTENTS_DATA range{};
            range.FileHandle = input.value;
            range.SourceFileOffset.QuadPart = offset;
            range.TargetFileOffset.QuadPart = offset;
            range.ByteCount.QuadPart = std::min(batch, aligned - offset);
            DWORD count = 0;
            if (!::DeviceIoControl(output.value, win32::fsctl_duplicate_extents_to_file, &range, sizeof range, nullptr, 0, &count, nullptr)) {
                output.reset();
                remove_file(destination);
                return false;
            }
            offset += range.ByteCount.QuadPart;
        }
        if (aligned != size.QuadPart) {
            LARGE_INTEGER tail{};
            tail.QuadPart = aligned;
            if (!::SetFilePointerEx(input.value, tail, nullptr, win32::file_begin) || !::SetFilePointerEx(output.value, tail, nullptr, win32::file_begin))
                winapi::fail("seek clone tail");
            std::vector<std::byte> bytes(static_cast<std::size_t>(size.QuadPart - aligned));
            DWORD count = 0;
            if (!::ReadFile(input.value, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) || count != bytes.size())
                winapi::fail("read clone tail");
            write(output.value, bytes);
        }
    } catch (...) {
        output.reset();
        remove_file(destination);
        throw;
    }
    return true;
}
void write_part(const std::filesystem::path& path, std::uint64_t offset, std::span<const std::byte> bytes, bool complete) {
    auto file = open(path, win32::generic_write, win32::open_always);
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max()))
        throw std::invalid_argument("expected a file offset within the Windows limit");
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!::SetFilePointerEx(file.value, position, nullptr, win32::file_begin))
        winapi::fail("SetFilePointerEx");
    write(file.value, bytes);
    if (complete)
        flush(file.value);
}
void sync_dir(const std::filesystem::path& dir) {
    auto path = dir.empty() ? std::filesystem::path{L"."} : dir;
    winapi::handle handle{::CreateFileW(winapi::path(path).c_str(), win32::generic_write,
                                        win32::file_share_read | win32::file_share_write | win32::file_share_delete, nullptr, win32::open_existing,
                                        win32::file_flag_backup_semantics, nullptr)};
    if (handle.value == win32::invalid_handle_value)
        winapi::fail("open publication directory");
    flush(handle.value);
}

namespace {
auto open_storage_entry(const std::filesystem::path& path) -> winapi::handle {
    return winapi::handle{::CreateFileW(winapi::path(path).c_str(), win32::file_read_attributes, win32::file_share_read | win32::file_share_write, nullptr,
                                        win32::open_existing, win32::file_flag_open_reparse_point | win32::file_flag_backup_semantics, nullptr)};
}

auto absent_storage_entry(DWORD error) noexcept -> bool { return error == win32::error_file_not_found || error == win32::error_path_not_found; }

auto measure_directory(const std::filesystem::path& path, storage_area area, storage_sample& sample) -> bool {
    std::error_code error;
    for (auto entry = std::filesystem::directory_iterator(path, error); !error && entry != std::filesystem::directory_iterator{}; entry.increment(error)) {
        const auto& child = entry->path();
        const auto file = open_storage_entry(child);
        if (file.value == win32::invalid_handle_value) {
            if (!absent_storage_entry(::GetLastError()))
                return false;
            continue;
        }
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        if (!::GetFileInformationByHandleEx(file.value, FileAttributeTagInfo, &attributes, sizeof attributes))
            return false;
        if ((attributes.FileAttributes & win32::file_attribute_reparse_point) != 0)
            continue;
        const auto name = winapi::utf8(child.filename().native());
        if ((attributes.FileAttributes & win32::file_attribute_directory) != 0) {
            if (!measure_directory(child, storage_directory(area, name), sample))
                return false;
        } else if (::GetFileType(file.value) == win32::file_type_disk) {
            FILE_STANDARD_INFO info{};
            if (!::GetFileInformationByHandleEx(file.value, FileStandardInfo, &info, sizeof info))
                return false;
            if (info.DeletePending)
                continue;
            const auto allocated = info.AllocationSize.QuadPart >= 0 ? std::optional{static_cast<std::uint64_t>(info.AllocationSize.QuadPart)} : std::nullopt;
            account_storage(storage_file(sample, area, name), static_cast<std::uint64_t>(info.EndOfFile.QuadPart), allocated);
        }
    }
    return !error;
}
}

auto storage_usage(const std::filesystem::path& root) -> storage_sample {
    if (root.empty())
        return {};
    std::error_code error;
    const auto absolute = std::filesystem::absolute(root, error).lexically_normal();
    if (error)
        return {};
    auto sample = empty_storage_sample();
    std::vector<winapi::handle> parents;
    const auto keep = [&](const std::filesystem::path& path) -> std::optional<bool> {
        auto handle = open_storage_entry(path);
        if (handle.value == win32::invalid_handle_value)
            return absent_storage_entry(::GetLastError()) ? std::optional{false} : std::nullopt;
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!::GetFileInformationByHandleEx(handle.value, FileAttributeTagInfo, &info, sizeof info) ||
            (info.FileAttributes & win32::file_attribute_reparse_point) != 0 || (info.FileAttributes & win32::file_attribute_directory) == 0)
            return {};
        parents.push_back(std::move(handle));
        return true;
    };
    auto directory = absolute.root_path();
    if (const auto opened = keep(directory); !opened || !*opened)
        return opened ? sample : storage_sample{};
    for (const auto& part : absolute.relative_path()) {
        if (part.empty())
            continue;
        directory /= part;
        if (const auto opened = keep(directory); !opened || !*opened)
            return opened ? sample : storage_sample{};
    }
    return measure_directory(directory, storage_area::root, sample) ? sample : storage_sample{};
}

void sync_filesystem(const std::filesystem::path& path) {
    std::vector<std::filesystem::path> directories{path};
    for (auto& entry : std::filesystem::recursive_directory_iterator(path)) {
        if (!entry.is_symlink() && entry.is_directory())
            directories.push_back(entry.path());
        if (entry.is_symlink() || !entry.is_regular_file())
            continue;
        auto file = open(entry.path(), win32::generic_write);
        flush(file.value);
    }
    for (auto& dir : std::views::reverse(directories))
        sync_dir(dir);
}
void touch_file(const std::filesystem::path& path) {
    winapi::handle file{::CreateFileW(winapi::path(path).c_str(), win32::file_read_attributes | win32::file_write_attributes,
                                      win32::file_share_read | win32::file_share_write | win32::file_share_delete, nullptr, win32::open_existing,
                                      win32::file_flag_open_reparse_point, nullptr)};
    if (file.value == win32::invalid_handle_value)
        winapi::fail("open file for timestamp update");
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!::GetFileInformationByHandleEx(file.value, FileAttributeTagInfo, &info, sizeof(info)))
        winapi::fail("inspect file for timestamp update");
    if ((info.FileAttributes & (win32::file_attribute_directory | win32::file_attribute_reparse_point)) != 0)
        throw unreadable{path};
    FILETIME now;
    ::GetSystemTimeAsFileTime(&now);
    if (!::SetFileTime(file.value, nullptr, nullptr, &now))
        winapi::fail("update modification time");
}
void durable_rename(const std::filesystem::path& from, const std::filesystem::path& to) {
    if (!::MoveFileExW(winapi::path(from).c_str(), winapi::path(to).c_str(), win32::movefile_replace_existing | win32::movefile_write_through))
        winapi::fail("MoveFileEx publication");
    sync_dir(to.parent_path());
    if (from.parent_path() != to.parent_path())
        sync_dir(from.parent_path());
}
void durable_write(const std::filesystem::path& target, std::span<const std::string_view> chunks, bool executable, std::string_view suffix) {
    const auto temp = temporary_path(target, suffix);
    if (std::filesystem::is_regular_file(target))
        executable = is_executable(target);
    auto temporary_file = open(temp, win32::generic_write, win32::create_new);
    try {
        {
            auto file = std::move(temporary_file);
            for (const auto chunk : chunks)
                write(file.value, std::as_bytes(std::span{chunk}));
            flush(file.value);
        }
        set_executable(temp, executable);
        durable_rename(temp, target);
    } catch (...) {
        ::DeleteFileW(winapi::path(temp).c_str());
        throw;
    }
}
void durable_private_write(const std::filesystem::path& target, std::string_view text) {
    HANDLE token_value = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), win32::token_query, &token_value))
        winapi::fail("read credential owner");
    winapi::handle token{token_value};
    DWORD size = 0;
    ::GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
    std::vector<std::byte> user(size);
    if (!::GetTokenInformation(token.value, TokenUser, user.data(), size, &size))
        winapi::fail("read credential owner SID");
    auto sid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
    EXPLICIT_ACCESSW access{};
    access.grfAccessPermissions = win32::file_all_access;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = win32::no_inheritance;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
    PACL acl = nullptr;
    auto status = ::SetEntriesInAclW(1, &access, nullptr, &acl);
    if (status != win32::error_success)
        winapi::fail("create credential ACL", status);
    struct free_acl {
        PACL acl;
        ~free_acl() { ::LocalFree(acl); }
    } free{acl};
    SECURITY_DESCRIPTOR descriptor{};
    if (!::InitializeSecurityDescriptor(&descriptor, win32::security_descriptor_revision) || !::SetSecurityDescriptorOwner(&descriptor, sid, false) ||
        !::SetSecurityDescriptorDacl(&descriptor, true, acl, false) ||
        !::SetSecurityDescriptorControl(&descriptor, win32::se_dacl_protected, win32::se_dacl_protected))
        winapi::fail("protect credential descriptor");
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), &descriptor, false};
    const auto temporary = temporary_path(target, ".private-write");
    winapi::handle created{
        ::CreateFileW(winapi::path(temporary).c_str(), win32::generic_write, 0, &attributes, win32::create_new, win32::file_flag_write_through, nullptr)};
    if (created.value == win32::invalid_handle_value)
        winapi::fail("create private credentials");
    try {
        {
            auto file = std::move(created);
            write(file.value, std::as_bytes(std::span{text}));
            flush(file.value);
        }
        durable_rename(temporary, target);
    } catch (...) {
        ::DeleteFileW(winapi::path(temporary).c_str());
        throw;
    }
}
namespace {
auto owner_only(HANDLE file) -> bool {
    PSID owner = nullptr;
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    auto status = ::GetSecurityInfo(file, SE_FILE_OBJECT, win32::owner_security_information | win32::dacl_security_information, &owner, nullptr, &acl, nullptr,
                                    &descriptor);
    struct free_descriptor {
        PSECURITY_DESCRIPTOR value;
        ~free_descriptor() {
            if (value)
                ::LocalFree(value);
        }
    } free{descriptor};
    if (status != win32::error_success || !owner || !acl || !::IsValidAcl(acl))
        return false;
    HANDLE value = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), win32::token_query, &value))
        return false;
    winapi::handle token{value};
    DWORD size = 0;
    ::GetTokenInformation(token.value, TokenUser, nullptr, 0, &size);
    std::vector<std::byte> user(size);
    if (!::GetTokenInformation(token.value, TokenUser, user.data(), size, &size))
        return false;
    auto sid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
    if (!::EqualSid(owner, sid))
        return false;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* entry = nullptr;
        if (!::GetAce(acl, i, &entry))
            return false;
        auto header = static_cast<ACE_HEADER*>(entry);
        if (header->AceType == win32::access_denied_ace_type)
            continue;
        if (header->AceType != win32::access_allowed_ace_type || !::EqualSid(&static_cast<ACCESS_ALLOWED_ACE*>(entry)->SidStart, sid))
            return false;
    }
    return true;
}
auto read_checked(std::filesystem::path path, std::uint64_t limit, bool secret) -> util::generator<std::span<const std::byte>> {
    winapi::handle file{::CreateFileW(winapi::path(path).c_str(), win32::generic_read | (secret ? win32::read_control : 0), win32::file_share_read, nullptr,
                                      win32::open_existing, win32::file_flag_open_reparse_point, nullptr)};
    if (file.value == win32::invalid_handle_value)
        throw unreadable{path};
    if (secret && !owner_only(file.value))
        throw unreadable{path};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(file.value, &info) || ::GetFileType(file.value) != win32::file_type_disk ||
        (info.dwFileAttributes & (win32::file_attribute_reparse_point | win32::file_attribute_directory)))
        throw unreadable{path};
    auto size = (std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
    if (size > limit)
        throw unreadable{path};
    std::array<std::byte, 1 << 16> buffer;
    std::uint64_t total = 0;
    for (;;) {
        DWORD n = 0;
        if (!::ReadFile(file.value, buffer.data(), static_cast<DWORD>(buffer.size()), &n, nullptr))
            throw unreadable{path};
        if (n == 0)
            break;
        total += n;
        if (total > size)
            throw unreadable{path};
        co_yield std::span<const std::byte>{buffer.data(), n};
    }
    if (total != size)
        throw unreadable{path};
}
}
auto read_plain(const std::filesystem::path& path, std::uint64_t limit) -> util::generator<std::span<const std::byte>> {
    return read_checked(path, limit, false);
}
auto read_private(const std::filesystem::path& path, std::uint64_t limit) -> util::generator<std::span<const std::byte>> {
    return read_checked(path, limit, true);
}
struct append_file::state {
    std::filesystem::path path;
    bool fresh;
    winapi::handle file;
    explicit state(const std::filesystem::path& path)
        : path(path), fresh(!std::filesystem::exists(path)), file(open(path, win32::file_append_data, win32::open_always)) {}
};
append_file::append_file(const std::filesystem::path& path) : state_(std::make_unique<state>(path)) {}
append_file::~append_file() = default;
void append_file::append(std::string_view records) {
    write(state_->file.value, std::as_bytes(std::span{records}));
    flush(state_->file.value);
    if (state_->fresh) {
        sync_dir(state_->path.parent_path());
        state_->fresh = false;
    }
}

void durable_append(const std::filesystem::path& path, std::string_view record) {
    bool fresh = !std::filesystem::exists(path);
    auto file = open(path, win32::file_append_data, win32::open_always);
    write(file.value, std::as_bytes(std::span{record}));
    flush(file.value);
    file.reset();
    if (fresh)
        sync_dir(path.parent_path());
}
auto remove_file(const std::filesystem::path& path) -> bool {
    winapi::handle file{::CreateFileW(winapi::path(path).c_str(), win32::delete_, win32::file_share_read | win32::file_share_write | win32::file_share_delete,
                                      nullptr, win32::open_existing, win32::file_flag_open_reparse_point | win32::file_flag_backup_semantics, nullptr)};
    if (file.value == win32::invalid_handle_value) {
        auto error = ::GetLastError();
        if (error == win32::error_file_not_found || error == win32::error_path_not_found)
            return false;
        winapi::fail("open file for deletion", error);
    }
    FILE_DISPOSITION_INFO_EX disposition{win32::file_disposition_flag_delete | win32::file_disposition_flag_posix_semantics |
                                         win32::file_disposition_flag_ignore_readonly_attribute};
    if (!::SetFileInformationByHandle(file.value, FileDispositionInfoEx, &disposition, sizeof disposition))
        winapi::fail("delete file");
    return true;
}
void durable_remove(const std::filesystem::path& path) {
    remove_file(path);
    sync_dir(path.parent_path());
}
void durable_directories(const std::filesystem::path& path) {
    std::vector<std::filesystem::path> made;
    for (auto p = path; !p.empty() && !std::filesystem::exists(p); p = p.parent_path()) {
        made.push_back(p);
        if (p == p.parent_path())
            break;
    }
    if (!path.empty())
        std::filesystem::create_directories(path);
    for (auto& p : made) {
        sync_dir(p);
        sync_dir(p.parent_path());
    }
}
struct dir_lock::state {
    winapi::handle file;
    state(const std::filesystem::path& dir, std::string_view what) {
        std::filesystem::create_directories(dir);
        file = open(dir / constants::lock_file, win32::generic_read | win32::generic_write, win32::open_always);
        OVERLAPPED offset{};
        if (!::LockFileEx(file.value, win32::lockfile_exclusive_lock | win32::lockfile_fail_immediately, 0, win32::maxdword, win32::maxdword, &offset)) {
            if (::GetLastError() == win32::error_lock_violation)
                throw lock_busy(std::format("expected {} {} free of other processes", what, dir.string()));
            winapi::fail("LockFileEx directory ownership");
        }
    }
};
dir_lock::dir_lock(const std::filesystem::path& dir, std::string_view what) : state_(std::make_unique<state>(dir, what)) {}
dir_lock::dir_lock(dir_lock&&) noexcept = default;
auto dir_lock::operator=(dir_lock&&) noexcept -> dir_lock& = default;
dir_lock::~dir_lock() = default;
}
namespace files {
mapping::mapping(const std::filesystem::path& path) {
    winapi::handle file{::CreateFileW(winapi::path(path).c_str(), win32::generic_read,
                                      win32::file_share_read | win32::file_share_write | win32::file_share_delete, nullptr, win32::open_existing, 0, nullptr)};
    if (file.value == win32::invalid_handle_value)
        winapi::fail("open mapped file");
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(file.value, &size))
        winapi::fail("GetFileSizeEx");
    const auto length = static_cast<std::size_t>(size.QuadPart);
    if (!length)
        return;
    winapi::handle section{::CreateFileMappingW(file.value, nullptr, win32::page_readonly, 0, 0, nullptr)};
    if (!section.value)
        winapi::fail("CreateFileMapping");
    const auto view = ::MapViewOfFile(section.value, win32::file_map_read, 0, 0, 0);
    if (!view)
        winapi::fail("MapViewOfFile");
    view_ = {static_cast<const std::byte*>(view), length};
}
mapping::~mapping() {
    if (!view_.empty())
        ::UnmapViewOfFile(view_.data());
}
}
