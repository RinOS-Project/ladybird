/*
 * Copyright (c) 2021-2022, Andreas Kling <kling@serenityos.org>
 * Copyright (c) 2021-2022, Kenneth Myhra <kennethmyhra@serenityos.org>
 * Copyright (c) 2021-2022, Sam Atkins <atkinssj@serenityos.org>
 * Copyright (c) 2022, Matthias Zimmerman <matthias291999@gmail.com>
 * Copyright (c) 2023, Cameron Youell <cameronyouell@gmail.com>
 * Copyright (c) 2024-2025, stasoid <stasoid@yahoo.com>
 * Copyright (c) 2025, ayeteadoe <ayeteadoe@gmail.com>
 * Copyright (c) 2026, Gregory Bertilson <gregory@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/ByteString.h>
#include <AK/ScopeGuard.h>
#include <AK/Utf16String.h>
#include <AK/Vector.h>
#include <LibCore/Process.h>
#include <LibCore/SocketAddress.h>
#include <LibCore/System.h>
#include <direct.h>
#include <sys/mman.h>

#include <AK/Windows.h>
#include <ws2tcpip.h>

namespace Core::System {

int windows_socketpair(SOCKET socks[2], int make_overlapped);
static ErrorOr<HANDLE> open_nt_directory(StringView syscall_name, StringView path, bool inheritable);
static ErrorOr<Vector<char16_t>> windows_path_as_utf16(StringView path, StringView syscall_name);
static ErrorOr<int> open_named_pipe(StringView path, int options, bool nonblocking);

static bool requests_nonblocking_io(int options)
{
    if (options & nonblocking_open_flag)
        return true;
#ifdef O_NONBLOCK
    if (options & O_NONBLOCK)
        return true;
#endif
    return false;
}

static bool is_named_pipe_path(StringView path)
{
    auto is_separator = [&](size_t index) { return path[index] == '/' || path[index] == '\\'; };
    auto matches_ascii_case_insensitively = [&](size_t offset, StringView value) {
        if (offset + value.length() > path.length())
            return false;
        for (size_t index = 0; index < value.length(); ++index) {
            auto path_character = path[offset + index];
            if (path_character == '/')
                path_character = '\\';
            auto value_character = value[index];
            if (path_character >= 'A' && path_character <= 'Z')
                path_character += 'a' - 'A';
            if (value_character >= 'A' && value_character <= 'Z')
                value_character += 'a' - 'A';
            if (path_character != value_character)
                return false;
        }
        return true;
    };

    if (path.length() >= 9 && is_separator(0) && is_separator(1) && matches_ascii_case_insensitively(2, ".\\pipe\\"sv))
        return true;

    // Remote named pipes use \\server\pipe\name (or the extended UNC form).
    // Do not let a nonblocking request fall through to the CRT open path,
    // which may wait for a server.
    if (path.length() < 10 || !is_separator(0) || !is_separator(1))
        return false;
    size_t server_start = 2;
    if (path.length() >= 8 && path[2] == '?' && is_separator(3) && matches_ascii_case_insensitively(4, "UNC\\"sv))
        server_start = 8;
    size_t server_end = server_start;
    while (server_end < path.length() && !is_separator(server_end))
        ++server_end;
    if (server_end == server_start || server_end + 6 > path.length() || !is_separator(server_end))
        return false;
    auto pipe_component = server_end + 1;
    if (!matches_ascii_case_insensitively(pipe_component, "pipe"sv))
        return false;
    auto pipe_name_separator = pipe_component + 4;
    return pipe_name_separator < path.length() && is_separator(pipe_name_separator);
}

ErrorOr<int> open(StringView path, int options, mode_t mode)
{
    if (path.is_null())
        return Error::from_syscall("open"sv, EFAULT);
    if (path.contains('\0'))
        return Error::from_syscall("open"sv, EINVAL);

    auto nonblocking = requests_nonblocking_io(options);
    if (is_named_pipe_path(path))
        return open_named_pipe(path, options, nonblocking);

#ifdef O_DIRECTORY
    if (options & O_DIRECTORY) {
        // Directory handles become RootDirectory values for the native relative-open path.
        int supported_options = O_DIRECTORY | O_CLOEXEC | nonblocking_open_flag;
#    ifdef O_NONBLOCK
        supported_options |= O_NONBLOCK;
#    endif
#    ifdef O_BINARY
        supported_options |= O_BINARY;
#    endif
#    ifdef O_TEXT
        supported_options |= O_TEXT;
#    endif
        if (options & ~supported_options)
            return Error::from_syscall("open"sv, ENOTSUP);
        if ((options & O_ACCMODE) != O_RDONLY)
            return Error::from_syscall("open"sv, EINVAL);
        return to_fd(TRY(open_nt_directory("open"sv, path, !(options & O_CLOEXEC))));
    }
#endif

    ByteString str = path;
    auto crt_options = options & ~nonblocking_open_flag;
#ifdef O_NONBLOCK
    crt_options &= ~O_NONBLOCK;
#endif
    int fd = _open(str.characters(), crt_options | O_BINARY | _O_OBTAIN_DIR, mode);
    if (fd < 0)
        return Error::from_syscall("open"sv, errno);
    ScopeGuard guard = [&] { _close(fd); };
    auto native_handle = _get_osfhandle(fd);
    if (nonblocking && GetFileType(reinterpret_cast<HANDLE>(native_handle)) != FILE_TYPE_DISK)
        return Error::from_syscall("open"sv, ENOTSUP);
    return dup(native_handle);
}

ErrorOr<void> close(int handle)
{
    if (is_socket(handle)) {
        if (closesocket(handle))
            return Error::from_windows_error();
    } else {
        if (!CloseHandle(to_handle(handle)))
            return Error::from_windows_error();
    }
    return { };
}

ErrorOr<size_t> read(int handle, Bytes buffer)
{
    DWORD n_read = 0;
    auto bytes_to_read = static_cast<DWORD>(min(buffer.size(), static_cast<size_t>(MAXDWORD)));
    if (!ReadFile(to_handle(handle), buffer.data(), bytes_to_read, &n_read, NULL)) {
        auto error = GetLastError();
        if (error == ERROR_NO_DATA || error == ERROR_PIPE_LISTENING)
            return Error::from_syscall("read"sv, EAGAIN);
        return Error::from_windows_error(error);
    }
    return n_read;
}

ErrorOr<size_t> write(int handle, ReadonlyBytes buffer)
{
    DWORD n_written = 0;
    auto bytes_to_write = static_cast<DWORD>(min(buffer.size(), static_cast<size_t>(MAXDWORD)));
    if (!WriteFile(to_handle(handle), buffer.data(), bytes_to_write, &n_written, NULL)) {
        auto error = GetLastError();
        if (error == ERROR_NO_DATA || error == ERROR_PIPE_LISTENING)
            return Error::from_syscall("write"sv, EAGAIN);
        return Error::from_windows_error(error);
    }
    if (!buffer.is_empty() && n_written == 0 && GetFileType(to_handle(handle)) == FILE_TYPE_PIPE)
        return Error::from_syscall("write"sv, EAGAIN);
    return n_written;
}

ErrorOr<off_t> lseek(int handle, off_t offset, int origin)
{
    static_assert(FILE_BEGIN == SEEK_SET && FILE_CURRENT == SEEK_CUR && FILE_END == SEEK_END, "SetFilePointerEx origin values are incompatible with lseek");
    LARGE_INTEGER new_pointer = {};
    if (!SetFilePointerEx(to_handle(handle), { .QuadPart = offset }, &new_pointer, origin))
        return Error::from_windows_error();
    return new_pointer.QuadPart;
}

ErrorOr<void> ftruncate(int handle, off_t length)
{
    auto position = TRY(lseek(handle, 0, SEEK_CUR));

    auto seek_result = lseek(handle, length, SEEK_SET);
    if (seek_result.is_error()) {
        auto error = seek_result.release_error();
        auto restore_result = lseek(handle, position, SEEK_SET);
        if (restore_result.is_error())
            dbgln("ftruncate: failed to restore file position after seek error: {}", restore_result.error());
        return error;
    }

    if (!SetEndOfFile(to_handle(handle))) {
        auto error = Error::from_windows_error();
        auto restore_result = lseek(handle, position, SEEK_SET);
        if (restore_result.is_error())
            dbgln("ftruncate: failed to restore file position after truncation error: {}", restore_result.error());
        return error;
    }

    auto restore_result = lseek(handle, position, SEEK_SET);
    if (restore_result.is_error())
        return restore_result.release_error();
    return { };
}

ErrorOr<struct stat> fstat(int handle)
{
    struct stat st = {};
    int fd = _open_osfhandle(TRY(dup(handle)), 0);
    ScopeGuard guard = [&] { _close(fd); };
    if (::fstat(fd, &st) < 0)
        return Error::from_syscall("fstat"sv, errno);
    return st;
}

ErrorOr<void> ioctl(int fd, unsigned request, int* arg)
{
    if (fd < 0)
        return Error::from_syscall("ioctl"sv, EBADF);
    if (!arg)
        return Error::from_syscall("ioctl"sv, EFAULT);

    auto socket = is_socket(fd);
    auto handle = to_handle(fd);
    auto file_type = GetFileType(handle);

    if (request == FIONBIO) {
        if (socket) {
            u_long nonblocking = *arg ? 1 : 0;
            if (::ioctlsocket(fd, request, &nonblocking) == SOCKET_ERROR)
                return Error::from_windows_error();
            return { };
        }
        if (file_type == FILE_TYPE_DISK)
            return { };
        if (file_type == FILE_TYPE_PIPE) {
            DWORD pipe_mode = PIPE_READMODE_BYTE | (*arg ? PIPE_NOWAIT : PIPE_WAIT);
            if (!SetNamedPipeHandleState(handle, &pipe_mode, nullptr, nullptr))
                return Error::from_windows_error();
            return { };
        }
        return Error::from_syscall("ioctl"sv, ENOTSUP);
    }

    if (request == FIONREAD) {
        if (socket) {
            u_long bytes_available = 0;
            if (::ioctlsocket(fd, request, &bytes_available) == SOCKET_ERROR)
                return Error::from_windows_error();
            *arg = bytes_available > INT_MAX ? INT_MAX : static_cast<int>(bytes_available);
            return { };
        }
        if (file_type == FILE_TYPE_PIPE) {
            DWORD bytes_available = 0;
            if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &bytes_available, nullptr))
                return Error::from_windows_error();
            *arg = bytes_available > INT_MAX ? INT_MAX : static_cast<int>(bytes_available);
            return { };
        }
    }

    return Error::from_syscall("ioctl"sv, ENOTSUP);
}

ErrorOr<ByteString> getcwd()
{
    auto* cwd = _getcwd(nullptr, 0);
    if (!cwd)
        return Error::from_syscall("getcwd"sv, errno);

    ByteString string_cwd(cwd);
    free(cwd);
    return string_cwd;
}

ErrorOr<void> chdir(StringView path)
{
    if (path.is_null())
        return Error::from_errno(EFAULT);

    ByteString path_string = path;
    if (::_chdir(path_string.characters()) < 0)
        return Error::from_syscall("chdir"sv, errno);
    return {};
}

ErrorOr<struct stat> stat(StringView path)
{
    if (path.is_null())
        return Error::from_syscall("stat"sv, EFAULT);

    struct stat st = {};
    ByteString path_string = path;
    if (::stat(path_string.characters(), &st) < 0)
        return Error::from_syscall("stat"sv, errno);
    return st;
}

ErrorOr<void> rmdir(StringView path)
{
    if (path.is_null())
        return Error::from_errno(EFAULT);

    ByteString path_string = path;
    if (_rmdir(path_string.characters()) < 0)
        return Error::from_syscall("rmdir"sv, errno);
    return {};
}

ErrorOr<void> unlink(StringView path)
{
    if (path.is_null())
        return Error::from_errno(EFAULT);

    ByteString path_string = path;
    if (_unlink(path_string.characters()) < 0)
        return Error::from_syscall("unlink"sv, errno);
    return {};
}

ErrorOr<void> mkdir(StringView path, mode_t)
{
    ByteString str = path;
    if (_mkdir(str.characters()) < 0)
        return Error::from_syscall("mkdir"sv, errno);
    return {};
}

static bool is_absolute_windows_path(StringView path)
{
    if (path.is_empty())
        return false;

    if (path[0] == '/' || path[0] == '\\')
        return true;

    if (path.length() < 3 || path[1] != ':')
        return false;

    auto drive = path[0];
    bool is_drive_letter = (drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z');
    return is_drive_letter && (path[2] == '/' || path[2] == '\\');
}

static ErrorOr<Vector<char16_t>> windows_path_as_utf16(StringView path, StringView syscall_name)
{
    auto utf16_path = Utf16String::try_from_utf8(path);
    if (utf16_path.is_error())
        return utf16_path.release_error();

    auto view = utf16_path.value().utf16_view();
    if (view.length_in_code_units() > USHRT_MAX / sizeof(char16_t))
        return Error::from_syscall(syscall_name, ENAMETOOLONG);

    Vector<char16_t> buffer;
    TRY(buffer.try_ensure_capacity(view.length_in_code_units() + 1));
    for (size_t index = 0; index < view.length_in_code_units(); ++index) {
        auto character = view.code_unit_at(index);
        TRY(buffer.try_append(character == u'/' ? u'\\' : character));
    }
    TRY(buffer.try_append(u'\0'));
    return buffer;
}

static ErrorOr<int> open_named_pipe(StringView path, int options, bool nonblocking)
{
    if (path.is_null())
        return Error::from_syscall("open"sv, EFAULT);
    if (!is_named_pipe_path(path))
        return Error::from_syscall("open"sv, ENOTSUP);

    int supported_options = O_ACCMODE | O_CREAT | O_TRUNC | O_EXCL | O_APPEND | O_CLOEXEC | nonblocking_open_flag;
#ifdef O_NONBLOCK
    supported_options |= O_NONBLOCK;
#endif
#ifdef O_BINARY
    supported_options |= O_BINARY;
#endif
#ifdef O_TEXT
    supported_options |= O_TEXT;
#endif
    if (options & ~supported_options)
        return Error::from_syscall("open"sv, ENOTSUP);
    if ((options & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
        return Error::from_syscall("open"sv, ENOTSUP);

    ACCESS_MASK desired_access = 0;
    switch (options & O_ACCMODE) {
    case O_RDONLY:
        desired_access = GENERIC_READ | FILE_WRITE_ATTRIBUTES;
        break;
    case O_WRONLY:
        desired_access = GENERIC_WRITE | FILE_READ_ATTRIBUTES;
        break;
    case O_RDWR:
        desired_access = GENERIC_READ | GENERIC_WRITE;
        break;
    default:
        return Error::from_syscall("open"sv, EINVAL);
    }

    auto path_buffer = TRY(windows_path_as_utf16(path, "open"sv));
    SECURITY_ATTRIBUTES security_attributes = { .nLength = sizeof(SECURITY_ATTRIBUTES), .lpSecurityDescriptor = nullptr, .bInheritHandle = !(options & O_CLOEXEC) };
    HANDLE pipe_handle = INVALID_HANDLE_VALUE;
    for (;;) {
        pipe_handle = CreateFileW(reinterpret_cast<LPCWSTR>(path_buffer.data()), desired_access,
            0, &security_attributes, OPEN_EXISTING, 0, nullptr);
        if (pipe_handle != INVALID_HANDLE_VALUE)
            break;

        auto error = GetLastError();
        if (error != ERROR_PIPE_BUSY)
            return Error::from_windows_error(error);
        if (nonblocking)
            return Error::from_syscall("open"sv, EAGAIN);
        if (!WaitNamedPipeW(reinterpret_cast<LPCWSTR>(path_buffer.data()), NMPWAIT_WAIT_FOREVER))
            return Error::from_windows_error();
    }

    // PIPE_NOWAIT supplies immediate EAGAIN-style reads on synchronous handles.
    DWORD pipe_mode = PIPE_READMODE_BYTE | (nonblocking ? PIPE_NOWAIT : PIPE_WAIT);
    if (!SetNamedPipeHandleState(pipe_handle, &pipe_mode, nullptr, nullptr)) {
        auto error = Error::from_windows_error();
        CloseHandle(pipe_handle);
        return error;
    }
    return to_fd(pipe_handle);
}

static ErrorOr<HANDLE> create_nt_file(StringView syscall_name, HANDLE directory_handle, Vector<char16_t>& path_buffer, size_t path_length,
    ACCESS_MASK desired_access, ULONG create_options, ULONG create_disposition, bool inheritable)
{
    if (path_length == 0)
        return Error::from_syscall(syscall_name, ENOENT);
    if (path_length > USHRT_MAX / sizeof(char16_t))
        return Error::from_syscall(syscall_name, ENAMETOOLONG);

    UNICODE_STRING object_name = { };
    object_name.Length = static_cast<USHORT>(path_length * sizeof(char16_t));
    object_name.MaximumLength = object_name.Length;
    object_name.Buffer = reinterpret_cast<PWSTR>(path_buffer.data());

    OBJECT_ATTRIBUTES object_attributes = { };
    object_attributes.Length = sizeof(object_attributes);
    object_attributes.RootDirectory = directory_handle;
    object_attributes.ObjectName = &object_name;
    object_attributes.Attributes = OBJ_CASE_INSENSITIVE;
    if (inheritable)
        object_attributes.Attributes |= OBJ_INHERIT;

    using NtCreateFileFunction = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    auto ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll)
        return Error::from_windows_error();
    AK_IGNORE_DIAGNOSTIC("-Wcast-function-type-mismatch",
        auto nt_create_file = reinterpret_cast<NtCreateFileFunction>(GetProcAddress(ntdll, "NtCreateFile"));
        if (!nt_create_file) return Error::from_windows_error(ERROR_PROC_NOT_FOUND);

        IO_STATUS_BLOCK io_status = { };
        HANDLE file_handle = INVALID_HANDLE_VALUE;
        auto status = nt_create_file(&file_handle, desired_access, &object_attributes, &io_status, nullptr, FILE_ATTRIBUTE_NORMAL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, create_disposition, create_options, nullptr, 0);
        if (status < 0) return Error::from_windows_error(RtlNtStatusToDosError(status));
        return file_handle;)
}

static ErrorOr<HANDLE> open_nt_path_relative_to_handle(StringView syscall_name, HANDLE directory_handle, StringView path,
    ACCESS_MASK desired_access, ULONG create_options, ULONG create_disposition, bool inheritable)
{
    if (path.is_empty())
        return Error::from_syscall(syscall_name, ENOENT);
    if (path.contains('\0'))
        return Error::from_syscall(syscall_name, EINVAL);

    auto path_buffer = TRY(windows_path_as_utf16(path, syscall_name));
    auto path_length = path_buffer.size() - 1;
    // A drive-relative path or an NTFS alternate stream would escape the
    // ordinary POSIX filename model. Do not reinterpret it as a dirfd lookup.
    for (size_t index = 0; index < path_length; ++index) {
        if (path_buffer[index] == u':')
            return Error::from_syscall(syscall_name, EINVAL);
    }

    return create_nt_file(syscall_name, directory_handle, path_buffer, path_length, desired_access, create_options, create_disposition, inheritable);
}

static ErrorOr<HANDLE> open_nt_directory(StringView syscall_name, StringView path, bool inheritable)
{
    if (path.is_null())
        return Error::from_syscall(syscall_name, EFAULT);
    if (path.is_empty())
        return Error::from_syscall(syscall_name, ENOENT);
    if (path.contains('\0'))
        return Error::from_syscall(syscall_name, EINVAL);

    auto input_path = TRY(windows_path_as_utf16(path, syscall_name));
    Vector<char16_t> full_path;
    TRY(full_path.try_resize(MAX_PATH));
    DWORD full_path_length = 0;
    for (;;) {
        auto length = GetFullPathNameW(reinterpret_cast<LPCWSTR>(input_path.data()), static_cast<DWORD>(full_path.size()),
            reinterpret_cast<LPWSTR>(full_path.data()), nullptr);
        if (length == 0)
            return Error::from_windows_error();
        if (length < full_path.size()) {
            full_path_length = length;
            break;
        }
        if (length >= USHRT_MAX / sizeof(char16_t))
            return Error::from_syscall(syscall_name, ENAMETOOLONG);
        TRY(full_path.try_resize(static_cast<size_t>(length) + 1));
    }

    auto is_ascii_equal = [&](size_t index, char expected) {
        if (index >= full_path_length)
            return false;
        auto character = full_path[index];
        if (character >= u'a' && character <= u'z')
            character -= u'a' - u'A';
        if (expected >= 'a' && expected <= 'z')
            expected -= 'a' - 'A';
        return character == static_cast<char16_t>(expected);
    };

    size_t prefix_length = 0;
    bool is_unc = false;
    if (full_path_length >= 8 && full_path[0] == u'\\' && full_path[1] == u'\\' && full_path[2] == u'?' && full_path[3] == u'\\'
        && is_ascii_equal(4, 'U') && is_ascii_equal(5, 'N') && is_ascii_equal(6, 'C') && full_path[7] == u'\\') {
        prefix_length = 8;
        is_unc = true;
    } else if (full_path_length >= 4 && full_path[0] == u'\\' && full_path[1] == u'\\' && (full_path[2] == u'?' || full_path[2] == u'.') && full_path[3] == u'\\') {
        prefix_length = 4;
    } else if (full_path_length >= 2 && full_path[0] == u'\\' && full_path[1] == u'\\') {
        prefix_length = 2;
        is_unc = true;
    } else if (full_path_length >= 3 && is_ascii_equal(1, ':') && full_path[2] == u'\\') {
        prefix_length = 0;
    } else {
        return Error::from_windows_error(ERROR_INVALID_NAME);
    }

    Vector<char16_t> nt_path;
    size_t nt_prefix_length = is_unc ? 8 : 4;
    TRY(nt_path.try_ensure_capacity(nt_prefix_length + full_path_length - prefix_length + 1));
    if (is_unc) {
        for (auto character : u"\\??\\UNC\\"sv)
            TRY(nt_path.try_append(character));
    } else {
        for (auto character : u"\\??\\"sv)
            TRY(nt_path.try_append(character));
    }
    for (size_t index = prefix_length; index < full_path_length; ++index)
        TRY(nt_path.try_append(full_path[index]));
    auto nt_path_length = nt_path.size();
    TRY(nt_path.try_append(u'\0'));

    return create_nt_file(syscall_name, nullptr, nt_path, nt_path_length, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, FILE_OPEN, inheritable);
}

static ErrorOr<HANDLE> open_path_for_stat(StringView path, bool nofollow)
{
    if (path.is_empty())
        return Error::from_syscall("fstatat"sv, ENOENT);

    auto path_buffer = TRY(windows_path_as_utf16(path, "fstatat"sv));
    auto flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (nofollow)
        flags |= FILE_FLAG_OPEN_REPARSE_POINT;

    auto file_handle = CreateFileW(reinterpret_cast<LPCWSTR>(path_buffer.data()), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags, nullptr);
    if (file_handle == INVALID_HANDLE_VALUE)
        return Error::from_windows_error();
    return file_handle;
}

static ErrorOr<struct stat> stat_from_handle(HANDLE file_handle, bool identify_symlink)
{
    auto result = TRY(fstat(to_fd(file_handle)));
    if (!identify_symlink)
        return result;

    FILE_ATTRIBUTE_TAG_INFO tag_info = { };
    if (!GetFileInformationByHandleEx(file_handle, FileAttributeTagInfo, &tag_info, sizeof(tag_info)))
        return Error::from_windows_error();

    if ((tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        && (tag_info.ReparseTag == IO_REPARSE_TAG_SYMLINK || tag_info.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT))
        result.st_mode = (result.st_mode & ~S_IFMT) | S_IFLNK;
    return result;
}

ErrorOr<int> openat(int directory_fd, StringView path, int options, mode_t mode)
{
    if (path.is_null())
        return Error::from_syscall("openat"sv, EFAULT);
    if (path.contains('\0'))
        return Error::from_syscall("openat"sv, EINVAL);
    if (directory_fd == AT_FDCWD || is_absolute_windows_path(path))
        return open(path, options, mode);

    int supported_options = O_ACCMODE | O_CREAT | O_TRUNC | O_EXCL | O_APPEND | O_CLOEXEC | nonblocking_open_flag;
#ifdef O_NONBLOCK
    supported_options |= O_NONBLOCK;
#endif
#ifdef O_BINARY
    supported_options |= O_BINARY;
#endif
#ifdef O_TEXT
    supported_options |= O_TEXT;
#endif
#ifdef O_DIRECTORY
    supported_options |= O_DIRECTORY;
#endif
    if (options & ~supported_options)
        return Error::from_syscall("openat"sv, ENOTSUP);

    ACCESS_MASK desired_access = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    switch (options & O_ACCMODE) {
    case O_RDONLY:
        desired_access |= FILE_READ_DATA;
        break;
    case O_WRONLY:
        desired_access |= (options & O_APPEND) && !(options & O_TRUNC) ? FILE_APPEND_DATA : FILE_WRITE_DATA;
        break;
    case O_RDWR:
        desired_access |= FILE_READ_DATA;
        desired_access |= (options & O_APPEND) && !(options & O_TRUNC) ? FILE_APPEND_DATA : FILE_WRITE_DATA;
        break;
    default:
        return Error::from_syscall("openat"sv, EINVAL);
    }
    if ((options & O_APPEND) && (options & O_TRUNC))
        desired_access |= FILE_APPEND_DATA;

    ULONG create_disposition = FILE_OPEN;
    if ((options & O_CREAT) && (options & O_EXCL))
        create_disposition = FILE_CREATE;
    else if ((options & O_CREAT) && (options & O_TRUNC))
        create_disposition = FILE_OVERWRITE_IF;
    else if (options & O_CREAT)
        create_disposition = FILE_OPEN_IF;
    else if (options & O_TRUNC)
        create_disposition = FILE_OVERWRITE;

    ULONG create_options = FILE_SYNCHRONOUS_IO_NONALERT;
#ifdef O_DIRECTORY
    if (options & O_DIRECTORY)
        create_options |= FILE_DIRECTORY_FILE;
#endif
    auto file_handle = TRY(open_nt_path_relative_to_handle("openat"sv, to_handle(directory_fd), path, desired_access, create_options, create_disposition, !(options & O_CLOEXEC)));
    if (requests_nonblocking_io(options) && GetFileType(file_handle) != FILE_TYPE_DISK) {
        CloseHandle(file_handle);
        return Error::from_syscall("openat"sv, ENOTSUP);
    }
    return to_fd(file_handle);
}

ErrorOr<struct stat> fstatat(int directory_fd, StringView path, int flags)
{
    if (path.is_null())
        return Error::from_syscall("fstatat"sv, EFAULT);
    if (flags & ~AT_SYMLINK_NOFOLLOW)
        return Error::from_syscall("fstatat"sv, ENOTSUP);
    if (path.contains('\0'))
        return Error::from_syscall("fstatat"sv, EINVAL);

    bool nofollow = flags & AT_SYMLINK_NOFOLLOW;
    HANDLE file_handle = INVALID_HANDLE_VALUE;
    if (directory_fd != AT_FDCWD && !is_absolute_windows_path(path)) {
        auto create_options = nofollow ? FILE_OPEN_REPARSE_POINT : 0;
        file_handle = TRY(open_nt_path_relative_to_handle("fstatat"sv, to_handle(directory_fd), path, FILE_READ_ATTRIBUTES,
            create_options, FILE_OPEN, false));
    } else {
        file_handle = TRY(open_path_for_stat(path, nofollow));
    }

    ScopeGuard close_handle = [&] { CloseHandle(file_handle); };
    return stat_from_handle(file_handle, nofollow);
}

ErrorOr<void*> mmap(void* address, size_t size, int protection, int flags, int file_handle, off_t offset, size_t alignment, StringView)
{
    // custom alignment is not supported
    if (alignment)
        return Error::from_syscall("mmap"sv, ENOTSUP);
    int fd = _open_osfhandle(TRY(dup(file_handle)), 0);
    ScopeGuard guard = [&] { _close(fd); };
    void* ptr = ::mmap(address, size, protection, flags, fd, offset);
    if (ptr == MAP_FAILED)
        return Error::from_syscall("mmap"sv, errno);
    return ptr;
}

ErrorOr<void> munmap(void* address, size_t size)
{
    if (::munmap(address, size) < 0)
        return Error::from_syscall("munmap"sv, errno);
    return {};
}

int getpid()
{
    return GetCurrentProcessId();
}

ErrorOr<int> dup(int handle)
{
    if (handle < 0) {
        return Error::from_windows_error(ERROR_INVALID_HANDLE);
    }
    if (is_socket(handle)) {
        WSAPROTOCOL_INFOW pi = {};
        if (WSADuplicateSocketW(handle, GetCurrentProcessId(), &pi))
            return Error::from_windows_error();
        SOCKET socket = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, &pi, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
        if (socket == INVALID_SOCKET)
            return Error::from_windows_error();
        return socket;
    } else {
        HANDLE new_handle = 0;
        if (!DuplicateHandle(GetCurrentProcess(), to_handle(handle), GetCurrentProcess(), &new_handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return Error::from_windows_error();
        return to_fd(new_handle);
    }
}

bool is_socket(int handle)
{
    // GetFileType reports FILE_TYPE_PIPE for both Winsock sockets and named pipes.
    if (GetFileType(to_handle(handle)) != FILE_TYPE_PIPE)
        return false;

    int socket_type = 0;
    int socket_type_size = sizeof(socket_type);
    return ::getsockopt(static_cast<SOCKET>(handle), SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&socket_type), &socket_type_size) == 0;
}

ErrorOr<void> bind(int sockfd, struct sockaddr const* name, socklen_t name_size)
{
    if (::bind(sockfd, name, name_size) == SOCKET_ERROR)
        return Error::from_windows_error();
    return {};
}

ErrorOr<void> listen(int sockfd, int backlog)
{
    if (::listen(sockfd, backlog) == SOCKET_ERROR)
        return Error::from_windows_error();
    return {};
}

ErrorOr<int> accept(int sockfd, struct sockaddr* addr, socklen_t* addr_size)
{
    auto fd = ::accept(sockfd, addr, addr_size);
    if (fd == INVALID_SOCKET)
        return Error::from_windows_error();
    return fd;
}

ErrorOr<void> connect(int sockfd, struct sockaddr const* address, socklen_t address_length)
{
    if (::connect(sockfd, address, address_length) == SOCKET_ERROR)
        return Error::from_windows_error();
    return {};
}

ErrorOr<size_t> send(int sockfd, ReadonlyBytes data, int flags)
{
    auto sent = ::send(sockfd, reinterpret_cast<char const*>(data.data()), static_cast<int>(data.size()), flags);

    if (sent == SOCKET_ERROR) {
        auto error = WSAGetLastError();

        return error == WSAEWOULDBLOCK
            ? Error::from_errno(EWOULDBLOCK)
            : Error::from_windows_error(error);
    }

    return sent;
}

ErrorOr<size_t> sendto(int sockfd, ReadonlyBytes data, int flags, struct sockaddr const* destination, socklen_t destination_length)
{
    auto sent = ::sendto(sockfd, reinterpret_cast<char const*>(data.data()), static_cast<int>(data.size()), flags, destination, destination_length);
    if (sent == SOCKET_ERROR)
        return Error::from_windows_error();
    return sent;
}

ErrorOr<size_t> recvfrom(int sockfd, Bytes buffer, int flags, struct sockaddr* address, socklen_t* address_length)
{
    auto received = ::recvfrom(sockfd, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), flags, address, address_length);
    if (received == SOCKET_ERROR)
        return Error::from_windows_error();
    return received;
}

ErrorOr<void> getsockname(int sockfd, struct sockaddr* name, socklen_t* name_size)
{
    if (::getsockname(sockfd, name, name_size) == SOCKET_ERROR)
        return Error::from_windows_error();
    return {};
}

ErrorOr<void> setsockopt(int sockfd, int level, int option, void const* value, socklen_t value_size)
{
    if (::setsockopt(sockfd, level, option, static_cast<char const*>(value), value_size) == SOCKET_ERROR)
        return Error::from_windows_error();
    return {};
}

ErrorOr<void> socketpair(int domain, int type, int protocol, int sv[2])
{
    if (domain != AF_LOCAL || type != SOCK_STREAM || protocol != 0)
        return Error::from_string_literal("Unsupported argument value");

    SOCKET socks[2] = {};
    if (windows_socketpair(socks, true))
        return Error::from_windows_error();

    sv[0] = socks[0];
    sv[1] = socks[1];
    return {};
}

ErrorOr<void> sleep_ms(u32 milliseconds)
{
    Sleep(milliseconds);
    return {};
}

unsigned hardware_concurrency()
{
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    // number of logical processors in the current group (max 64)
    return si.dwNumberOfProcessors;
}

u64 physical_memory_bytes()
{
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    return ms.ullTotalPhys;
}

ErrorOr<ByteString> current_executable_path()
{
    return TRY(Process::get_name()).to_byte_string();
}

ErrorOr<void> set_close_on_exec(int handle, bool enabled)
{
    if (!SetHandleInformation(to_handle(handle), HANDLE_FLAG_INHERIT, enabled ? 0 : HANDLE_FLAG_INHERIT))
        return Error::from_windows_error();
    return {};
}

ErrorOr<Array<int, 2>> pipe2(int flags)
{
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = (flags & O_CLOEXEC) ? FALSE : TRUE;

    HANDLE read_handle = nullptr;
    HANDLE write_handle = nullptr;
    if (!CreatePipe(&read_handle, &write_handle, &sa, 0))
        return Error::from_windows_error();

    return Array<int, 2> { to_fd(read_handle), to_fd(write_handle) };
}

ErrorOr<bool> isatty(int handle)
{
    return GetFileType(to_handle(handle)) == FILE_TYPE_CHAR;
}

ErrorOr<int> socket(int domain, int type, int protocol)
{
    auto socket = ::socket(domain, type, protocol);
    if (socket == INVALID_SOCKET)
        return Error::from_windows_error();
    return socket;
}

ErrorOr<AddressInfoVector> getaddrinfo(char const* nodename, char const* servname, struct addrinfo const& hints)
{
    struct addrinfo* results = nullptr;

    int rc = ::getaddrinfo(nodename, servname, &hints, &results);
    if (rc != 0)
        return Error::from_windows_error(rc);

    Vector<struct addrinfo> addresses;

    for (auto* result = results; result != nullptr; result = result->ai_next)
        TRY(addresses.try_append(*result));

    return AddressInfoVector { move(addresses), results };
}

ErrorOr<void> kill(pid_t pid, int signal)
{
    if (signal == SIGTERM) {
        if (!EnumWindows([](HWND hwnd, LPARAM l_param) -> BOOL {
                DWORD window_pid = 0;
                GetWindowThreadProcessId(hwnd, &window_pid);
                if (window_pid == static_cast<DWORD>(l_param)) {
                    PostMessage(hwnd, WM_CLOSE, 0, 0);
                }
                return TRUE;
            },
                pid))
            return Error::from_windows_error();
    } else {
        return Error::from_string_literal("Unsupported signal value");
    }
    return {};
}

ErrorOr<size_t> transfer_file_through_socket(int source_fd, int target_fd, size_t source_offset, size_t source_length)
{
    // FIXME: We could use TransmitFile (https://learn.microsoft.com/en-us/windows/win32/api/mswsock/nf-mswsock-transmitfile)
    //        here. But in order to transmit a subset of the file, we have to use overlapped IO.

    static auto allocation_granularity = []() {
        SYSTEM_INFO system_info {};
        GetSystemInfo(&system_info);

        return system_info.dwAllocationGranularity;
    }();

    // MapViewOfFile requires the offset to be aligned to the system allocation granularity, so we must handle that here.
    auto aligned_source_offset = (source_offset / allocation_granularity) * allocation_granularity;
    auto offset_adjustment = source_offset - aligned_source_offset;
    auto mapped_source_length = source_length + offset_adjustment;

    auto* mapped = TRY(mmap(nullptr, mapped_source_length, PROT_READ, MAP_SHARED, source_fd, aligned_source_offset));
    ScopeGuard guard { [&]() { (void)munmap(mapped, mapped_source_length); } };

    return send(target_fd, { static_cast<u8*>(mapped) + offset_adjustment, source_length }, 0);
}

}
