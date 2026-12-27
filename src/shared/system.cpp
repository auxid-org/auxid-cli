// auxid: what differs between operating systems.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "system.hpp"

#include <llvm/ADT/STLExtras.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/StringSaver.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <vector>

#if defined(_WIN32)
#  include <llvm/Support/JSON.h>

#  define NOMINMAX
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
// After windows.h, which it needs.
#  include <tlhelp32.h>
#endif

using llvm::StringRef;

namespace av
{
  auto is_own_header(StringRef path) -> bool
  {
    return StringRef(llvm::sys::path::convert_to_slash(path)).ends_with("auxid/validator.hpp");
  }

  auto split_command(StringRef command) -> std::vector<std::string>
  {
    llvm::BumpPtrAllocator memory;
    llvm::StringSaver saver(memory);
    llvm::SmallVector<const char *> words;
#if defined(_WIN32)
    llvm::cl::TokenizeWindowsCommandLine(command, saver, words);
#else
    llvm::cl::TokenizeGNUCommandLine(command, saver, words);
#endif
    return {words.begin(), words.end()};
  }

  auto shorten(const std::string &file) -> std::string
  {
    std::error_code failed;
    static const std::string here = std::filesystem::weakly_canonical(".", failed).generic_string() + "/";
    const std::string path = std::filesystem::weakly_canonical(file, failed).generic_string();
    if (failed || path.empty())
      return file;
    return StringRef(path).starts_with(here) ? path.substr(here.size()) : path;
  }

  auto is_outside(StringRef file) -> bool
  {
    return file.starts_with("/") || (file.size() > 1 && file[1] == ':');
  }

  auto is_in(StringRef file, const std::vector<std::string> &places) -> bool
  {
    const std::string all = "/" + file.str() + "/";
    const auto has = [&all](StringRef place) {
      StringRef name = place.trim("/");
      name.consume_front("./");
      return !name.empty() && StringRef(all).contains("/" + name.str() + "/");
    };
    // A whole path may be below the current directory, and then `file` does not begin like it.
    return llvm::any_of(places, [&has](const std::string &p) { return has(p) || (is_outside(p) && has(shorten(p))); });
  }

  auto set_env(const char *name, const std::string &value) -> void
  {
#if defined(_WIN32)
    ::_putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
  }

#if defined(_WIN32)
  namespace
  {
    // The tools themselves are set to UTF-8 by their manifest, so this asks for what the system uses.
    auto old_encoding() -> UINT
    {
      DWORD page = 0;
      const int got = ::GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                                        reinterpret_cast<LPWSTR>(&page), sizeof(page) / sizeof(wchar_t));
      return got != 0 && page != 0 ? page : 1252;
    }
  } // namespace
#endif

  auto is_plain_path(const std::string &path) -> bool
  {
#if defined(_WIN32)
    return llvm::isASCII(path);
#else
    static_cast<void>(path);
    return true;
#endif
  }

  auto to_utf8(llvm::StringRef text) -> std::string
  {
#if defined(_WIN32)
    if (llvm::json::isUTF8(text))
      return text.str();
    const UINT page = old_encoding();
    std::string all;
    while (!text.empty())
    {
      const size_t end = text.find('\n');
      const llvm::StringRef line = text.take_front(end == llvm::StringRef::npos ? end : end + 1);
      text = text.drop_front(line.size());
      if (llvm::json::isUTF8(line))
      {
        all += line;
        continue;
      }
      std::wstring wide(line.size(), L'\0'); // Never more units than there were bytes.
      wide.resize(::MultiByteToWideChar(page, 0, line.data(), static_cast<int>(line.size()), wide.data(),
                                        static_cast<int>(wide.size())));
      std::string narrow(wide.size() * 3, '\0');
      narrow.resize(::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), narrow.data(),
                                          static_cast<int>(narrow.size()), nullptr, nullptr));
      all += wide.empty() ? llvm::json::fixUTF8(line) : narrow;
    }
    return all;
#else
    return text.str();
#endif
  }

  auto file_name(llvm::StringRef path) -> std::string
  {
    return llvm::sys::path::filename(path).str();
  }

  auto start_log(const std::string &path) -> void
  {
    if (path.empty())
      return;
    std::error_code failed;
    llvm::sys::fs::create_directories(llvm::sys::path::parent_path(path));
    const llvm::raw_fd_ostream empty(path, failed);
  }

  auto find_program(const std::string &program) -> std::optional<std::string>
  {
    if (llvm::sys::path::has_parent_path(program))
      return llvm::sys::fs::can_execute(program) ? std::optional(program) : std::nullopt;
    const auto found = llvm::sys::findProgramByName(program);
    return found ? std::optional(*found) : std::nullopt;
  }

#if defined(_WIN32)
  // In units of the system, or 0.
  auto start_time(HANDLE process) -> std::uint64_t
  {
    FILETIME created = {};
    FILETIME other = {};
    if (!GetProcessTimes(process, &created, &other, &other, &other))
      return 0;
    return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
  }

  // Puts what the program had started before it was in the job into it too. On a busy computer, that can be the whole
  // work: the lean of elan only starts the real one.
  auto add_descendants(HANDLE job, const llvm::sys::ProcessInfo &program) -> void
  {
    // Windows uses numbers again, so a process that is older only looks like a child.
    const std::uint64_t start = start_time(program.Process);
    std::vector<DWORD> family = {static_cast<DWORD>(program.Pid)};
    for (bool found = true; found;)
    {
      found = false;
      const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      if (all == INVALID_HANDLE_VALUE)
        return;
      PROCESSENTRY32W one = {};
      one.dwSize = sizeof(one);
      for (BOOL more = Process32FirstW(all, &one); more; more = Process32NextW(all, &one))
      {
        if (!llvm::is_contained(family, one.th32ParentProcessID) || llvm::is_contained(family, one.th32ProcessID))
          continue;
        const HANDLE child = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
                                         FALSE, one.th32ProcessID);
        if (!child)
          continue;
        if (start != 0 && start_time(child) >= start)
        {
          AssignProcessToJobObject(job, child);
          family.push_back(one.th32ProcessID);
          found = true;
        }
        CloseHandle(child);
      }
      CloseHandle(all);
    }
  }

  auto wait_limited(const llvm::sys::ProcessInfo &started, unsigned seconds, std::string *why) -> int
  {
    // What is in a job stays together: everything that the program starts from now on is in it too.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    const bool is_in_job = job && AssignProcessToJobObject(job, started.Process);
    if (is_in_job)
      add_descendants(job, started);
    if (is_in_job && WaitForSingleObject(started.Process, seconds * 1000) == WAIT_TIMEOUT)
    {
      // One that was just being started when the job was made may have been missed.
      add_descendants(job, started);
      TerminateJobObject(job, 1);
      // Their files are only closed once they are really gone.
      JOBOBJECT_BASIC_ACCOUNTING_INFORMATION left = {};
      for (int i = 0; i < 500; ++i)
      {
        if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &left, sizeof(left), nullptr) ||
            left.ActiveProcesses == 0)
          break;
        Sleep(10);
      }
      static_cast<void>(llvm::sys::Wait(started, std::nullopt));
      CloseHandle(job);
      if (why)
        *why = "Child timed out";
      return -2;
    }
    if (job)
      CloseHandle(job);
    return llvm::sys::Wait(started, seconds, why).ReturnCode;
  }
#endif

  auto run_limited(StringRef program, llvm::ArrayRef<StringRef> args,
                   llvm::ArrayRef<std::optional<StringRef>> redirects, unsigned seconds, std::string *why) -> int
  {
#if defined(_WIN32)
    if (seconds != 0)
    {
      bool failed = false;
      const auto started = llvm::sys::ExecuteNoWait(program, args, std::nullopt, redirects, 0, why, &failed);
      return failed ? -1 : wait_limited(started, seconds, why);
    }
#endif
    return llvm::sys::ExecuteAndWait(program, args, std::nullopt, redirects, seconds, 0, why);
  }
} // namespace av
