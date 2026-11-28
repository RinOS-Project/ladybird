/*
 * Copyright (c) 2026, RinOS contributors
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Platform.h>

#if !defined(AK_OS_WINDOWS)
#    error "This file is only available on Windows"
#endif

#include <AK/NumericLimits.h>
#include <LibCore/Platform/ProcessStatistics.h>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Version 2 maps the API to K32GetProcessMemoryInfo in Kernel32, avoiding an
// additional Psapi.dll runtime dependency.
#define PSAPI_VERSION 2
#include <psapi.h>

// Keep the project's Windows compatibility declarations after platform SDK
// headers, as required by AK/Windows.h.
#include <AK/Windows.h>

namespace Core::Platform {

static u64 filetime_to_ticks(FILETIME const& time)
{
    return (static_cast<u64>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

static void clear_published_process_values(ProcessInfo& process)
{
    process.cpu_percent = 0.0f;
    process.memory_usage_bytes = 0;
    process.cpu_percent_available = false;
    process.memory_usage_available = false;
}

static void clear_process_sample(ProcessInfo& process)
{
    clear_published_process_values(process);
    process.time_spent_in_process = 0;
    process.process_start_time_ticks = 0;
    process.has_process_identity = false;
    process.has_cpu_sample = false;
}

static bool process_query_error_is_transient(DWORD error)
{
    return error == ERROR_ACCESS_DENIED || error == ERROR_INVALID_PARAMETER;
}

ErrorOr<void> update_process_statistics(ProcessStatistics& statistics)
{
    for (auto& process : statistics.processes)
        clear_published_process_values(*process);

    FILETIME idle_time { };
    FILETIME kernel_time { };
    FILETIME user_time { };
    if (!GetSystemTimes(&idle_time, &kernel_time, &user_time))
        return Error::from_windows_error();

    auto const kernel_ticks = filetime_to_ticks(kernel_time);
    auto const user_ticks = filetime_to_ticks(user_time);
    if (user_ticks > NumericLimits<u64>::max() - kernel_ticks)
        return Error::from_string_literal("Windows system CPU counter overflowed");

    auto const system_ticks = kernel_ticks + user_ticks;
    auto const active_processor_count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (active_processor_count == 0)
        return Error::from_windows_error();

    auto const previous_system_ticks = statistics.total_time_scheduled;
    auto const system_ticks_decreased = system_ticks < previous_system_ticks;
    auto const system_tick_delta = system_ticks_decreased ? 0 : system_ticks - previous_system_ticks;
    statistics.total_time_scheduled = system_ticks;

    for (auto& process_owner : statistics.processes) {
        auto& process = *process_owner;
        if (process.pid <= 0) {
            clear_process_sample(process);
            continue;
        }

        auto process_handle = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(process.pid));
        auto const can_read_memory = process_handle != nullptr;
        if (!process_handle && GetLastError() == ERROR_ACCESS_DENIED)
            process_handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(process.pid));
        if (!process_handle) {
            auto const error = GetLastError();
            clear_process_sample(process);
            if (!process_query_error_is_transient(error))
                return Error::from_windows_error(error);
            continue;
        }

        FILETIME creation_time { };
        FILETIME exit_time { };
        FILETIME process_kernel_time { };
        FILETIME process_user_time { };
        auto const queried = GetProcessTimes(process_handle, &creation_time, &exit_time, &process_kernel_time, &process_user_time);
        auto const query_error = queried ? ERROR_SUCCESS : GetLastError();
        PROCESS_MEMORY_COUNTERS_EX memory_counters { };
        bool memory_queried = false;
        if (queried && can_read_memory) {
            memory_counters.cb = sizeof(memory_counters);
            memory_queried = K32GetProcessMemoryInfo(process_handle, reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&memory_counters), sizeof(memory_counters));
        }
        CloseHandle(process_handle);
        if (!queried) {
            clear_process_sample(process);
            if (!process_query_error_is_transient(query_error))
                return Error::from_windows_error(query_error);
            continue;
        }

        if (memory_queried) {
            process.memory_usage_bytes = static_cast<u64>(memory_counters.WorkingSetSize);
            process.memory_usage_available = true;
        }

        auto const start_ticks = filetime_to_ticks(creation_time);
        auto const process_kernel_ticks = filetime_to_ticks(process_kernel_time);
        auto const process_user_ticks = filetime_to_ticks(process_user_time);
        if (process_user_ticks > NumericLimits<u64>::max() - process_kernel_ticks) {
            clear_process_sample(process);
            return Error::from_string_literal("Windows process CPU counter overflowed");
        }

        auto const process_ticks = process_kernel_ticks + process_user_ticks;
        auto const same_process = process.has_process_identity && process.process_start_time_ticks == start_ticks;
        if (!same_process || !process.has_cpu_sample || system_ticks_decreased) {
            process.process_start_time_ticks = start_ticks;
            process.time_spent_in_process = process_ticks;
            process.has_process_identity = true;
            process.has_cpu_sample = true;
            continue;
        }

        if (process_ticks < process.time_spent_in_process) {
            process.process_start_time_ticks = start_ticks;
            process.time_spent_in_process = process_ticks;
            process.has_process_identity = true;
            process.has_cpu_sample = true;
            continue;
        }

        if (system_tick_delta == 0)
            continue;

        auto const process_tick_delta = process_ticks - process.time_spent_in_process;
        process.time_spent_in_process = process_ticks;
        process.cpu_percent = static_cast<float>(static_cast<double>(process_tick_delta) * 100.0 * static_cast<double>(active_processor_count) / static_cast<double>(system_tick_delta));
        process.cpu_percent_available = true;
        process.has_process_identity = true;
        process.has_cpu_sample = true;
    }

    return { };
}

}
