/*
 * Copyright (c) 2026, RinOS contributors
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteString.h>
#include <AK/ScopeGuard.h>
#include <AK/Utf16String.h>
#include <AK/Vector.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibTest/TestCase.h>
#include <fcntl.h>

#if !defined(AK_OS_WINDOWS)
#    include <unistd.h>
#endif

#include <AK/Windows.h>

#if defined(AK_OS_WINDOWS)
static ErrorOr<Vector<wchar_t>> utf8_path_as_wide(StringView path)
{
    auto utf16_path = TRY(Utf16String::try_from_utf8(path));
    auto utf16_view = utf16_path.utf16_view();

    Vector<wchar_t> wide_path;
    TRY(wide_path.try_ensure_capacity(utf16_view.length_in_code_units() + 1));
    for (size_t index = 0; index < utf16_view.length_in_code_units(); ++index)
        TRY(wide_path.try_append(static_cast<wchar_t>(utf16_view.code_unit_at(index))));
    TRY(wide_path.try_append(L'\0'));
    return wide_path;
}
#endif

TEST_CASE(system_openat_directory_handle)
{
    auto directory_path = ByteString::formatted("{}/libcore-openat-{}", Core::StandardPaths::tempfile_directory(), Core::System::getpid());
    auto file_path = ByteString::formatted("{}/payload", directory_path);
    auto symlink_path = ByteString::formatted("{}/payload-link", directory_path);

    auto mkdir_result = Core::System::mkdir(directory_path, 0700);
    if (mkdir_result.is_error()) {
        warnln("Failed to create the openat test directory: {}", mkdir_result.error());
        EXPECT(false);
        return;
    }

    int directory_fd = -1;
    int file_fd = -1;
    ScopeGuard cleanup = [&] {
        if (file_fd >= 0)
            (void)Core::System::close(file_fd);
        if (directory_fd >= 0)
            (void)Core::System::close(directory_fd);
        (void)Core::System::unlink(symlink_path);
        (void)Core::System::unlink(file_path);
        (void)Core::System::rmdir(directory_path);
    };

    directory_fd = TRY_OR_FAIL(Core::System::open(directory_path, O_DIRECTORY | O_CLOEXEC));
    file_fd = TRY_OR_FAIL(Core::System::openat(directory_fd, "payload"sv, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));

    constexpr auto initial_contents = "openat-root-handle"sv;
    EXPECT_EQ(TRY_OR_FAIL(Core::System::write(file_fd, initial_contents.bytes())), initial_contents.length());

    auto initial_stat = TRY_OR_FAIL(Core::System::fstatat(directory_fd, "payload"sv, 0));
    EXPECT_EQ(initial_stat.st_size, static_cast<off_t>(initial_contents.length()));

    auto duplicate_fd = Core::System::openat(directory_fd, "payload"sv, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    EXPECT(duplicate_fd.is_error());
    if (!duplicate_fd.is_error())
        (void)Core::System::close(duplicate_fd.release_value());

    {
        auto append_fd = TRY_OR_FAIL(Core::System::openat(directory_fd, "payload"sv, O_WRONLY | O_APPEND | O_CLOEXEC));
        ScopeGuard close_append_fd = [&] { (void)Core::System::close(append_fd); };
        EXPECT_EQ(TRY_OR_FAIL(Core::System::write(append_fd, "!"sv.bytes())), static_cast<size_t>(1));
    }

    auto appended_stat = TRY_OR_FAIL(Core::System::fstatat(directory_fd, "payload"sv, 0));
    EXPECT_EQ(appended_stat.st_size, static_cast<off_t>(initial_contents.length() + 1));

    {
        auto truncate_fd = TRY_OR_FAIL(Core::System::openat(directory_fd, "payload"sv, O_WRONLY | O_TRUNC | O_CLOEXEC));
        ScopeGuard close_truncate_fd = [&] { (void)Core::System::close(truncate_fd); };
        EXPECT_EQ(TRY_OR_FAIL(Core::System::write(truncate_fd, "x"sv.bytes())), static_cast<size_t>(1));
    }

    auto truncated_stat = TRY_OR_FAIL(Core::System::fstatat(directory_fd, "payload"sv, 0));
    EXPECT_EQ(truncated_stat.st_size, static_cast<off_t>(1));

    bool symlink_created = false;
#if defined(AK_OS_WINDOWS)
    auto wide_link_path = TRY_OR_FAIL(utf8_path_as_wide(symlink_path));
    auto wide_link_target = TRY_OR_FAIL(utf8_path_as_wide("payload"sv));
    symlink_created = CreateSymbolicLinkW(wide_link_path.data(), wide_link_target.data(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
    if (!symlink_created)
        warnln("Skipping symlink stat checks because CreateSymbolicLinkW failed: {}", GetLastError());
#else
    symlink_created = ::symlink("payload", symlink_path.characters()) == 0;
    if (!symlink_created)
        warnln("Skipping symlink stat checks because symlink() failed: {}", strerror(errno));
#endif
    if (symlink_created) {
        auto symlink_stat = Core::System::fstatat(directory_fd, "payload-link"sv, AT_SYMLINK_NOFOLLOW);
        EXPECT(!symlink_stat.is_error());
        if (!symlink_stat.is_error())
            EXPECT(S_ISLNK(symlink_stat.release_value().st_mode));

        auto followed_symlink_stat = TRY_OR_FAIL(Core::System::fstatat(directory_fd, "payload-link"sv, 0));
        EXPECT_EQ(followed_symlink_stat.st_size, static_cast<off_t>(1));
    }

    auto absolute_fd = Core::System::openat(directory_fd, file_path, O_RDONLY | O_CLOEXEC);
    EXPECT(!absolute_fd.is_error());
    if (!absolute_fd.is_error())
        EXPECT(!Core::System::close(absolute_fd.release_value()).is_error());

    auto directory_only_file_fd = Core::System::open(file_path, O_DIRECTORY | O_CLOEXEC);
    EXPECT(directory_only_file_fd.is_error());
    if (!directory_only_file_fd.is_error())
        (void)Core::System::close(directory_only_file_fd.release_value());
}
