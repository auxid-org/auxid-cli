// auxid: the table of versions, which is hosted and signed. table/README.md describes it.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "table.hpp"

#include "places.hpp"
#include "project.hpp"
#include "system.hpp"

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Base64.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/VersionTuple.h>
#include <llvm/Support/raw_ostream.h>

#include <monocypher-ed25519.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <map>

using namespace llvm;
namespace fs = std::filesystem;

namespace cli
{
  namespace
  {
    constexpr const char *SOURCE = "https://github.com/auxid-org/auxid-cli";
    constexpr const char *BRANCH = "refs/heads/table";
    constexpr const char *FORMAT = "1"; // A table of another format needs newer tools.
    constexpr StringRef BEGIN = "-----BEGIN SSH SIGNATURE-----";
    constexpr StringRef END = "-----END SSH SIGNATURE-----";
    constexpr StringRef NAMESPACE = "auxid-table"; // So that no other signature of the same key passes for a table.
    constexpr unsigned SECONDS = 20;

    auto setting(const char *name) -> std::string
    {
      const char *value = std::getenv(name);
      return value ? value : "";
    }

    // Public keys as in a .pub file, without "ssh-ed25519" and the comment. Another one is for tests.
    auto signers() -> std::vector<std::string>
    {
      const std::string other = setting("AUXID_TABLE_KEY");
      std::vector<std::string> keys;
      SmallVector<StringRef> words;
      SplitString(other.empty() ? StringRef(AUXID_TABLE_SIGNERS) : StringRef(other), words, " ,\n");
      for (const StringRef w : words)
        if (std::vector<char> key; w.starts_with("AAAA") && !errorToBool(decodeBase64(w, key)))
          keys.emplace_back(key.begin(), key.end());
      return keys;
    }

    // A text in the format of SSH: its length in four bytes, and then the text.
    auto take(StringRef &from) -> std::optional<StringRef>
    {
      if (from.size() < 4)
        return std::nullopt;
      const uint32_t size = support::endian::read32be(from.data());
      if (size > from.size() - 4)
        return std::nullopt;
      const StringRef text = from.substr(4, size);
      from = from.drop_front(4 + static_cast<size_t>(size));
      return text;
    }

    auto put(std::string &to, StringRef text) -> void
    {
      std::array<char, 4> size{};
      support::endian::write32be(size.data(), static_cast<uint32_t>(text.size()));
      to.append(size.data(), size.size());
      to += text;
    }

    // What `ssh-keygen -Y sign -n auxid-table` makes. Its format is in PROTOCOL.sshsig of OpenSSH.
    auto is_signed(StringRef body, StringRef signature) -> bool
    {
      std::string packed;
      for (const char c : signature)
        if (c != '\n')
          packed += c;
      std::vector<char> raw;
      if (errorToBool(decodeBase64(packed, raw)))
        return false;
      StringRef rest(raw.data(), raw.size());
      if (!rest.consume_front("SSHSIG") || !rest.consume_front(StringRef("\0\0\0\1", 4)))
        return false;
      const auto key = take(rest);
      const auto space = take(rest);
      const auto reserved = take(rest);
      const auto hash_name = take(rest);
      auto last = take(rest);
      if (!key || !space || !reserved || !hash_name || !last || !rest.empty() || *space != NAMESPACE ||
          !reserved->empty() || *hash_name != "sha512")
        return false;
      const auto kind = take(*last);
      const auto value = take(*last);
      if (!kind || !value || !last->empty() || *kind != "ssh-ed25519" || value->size() != 64)
        return false;
      if (!is_contained(signers(), key->str()))
        return false;
      StringRef in_key = *key;
      const auto key_kind = take(in_key);
      const auto point = take(in_key);
      if (!key_kind || !point || *key_kind != "ssh-ed25519" || point->size() != 32 || !in_key.empty())
        return false;

      std::array<uint8_t, 64> hash{};
      crypto_sha512(hash.data(), body.bytes_begin(), body.size());
      std::string message = "SSHSIG";
      put(message, NAMESPACE);
      put(message, "");
      put(message, "sha512");
      put(message, StringRef(reinterpret_cast<const char *>(hash.data()), hash.size()));
      return crypto_ed25519_check(value->bytes_begin(), point->bytes_begin(), StringRef(message).bytes_begin(),
                                  message.size()) == 0;
    }

    auto cache() -> std::string
    {
      SmallString<128> path;
      const std::string other = setting("AUXID_CACHE");
      if (!other.empty())
        path = other;
      else if (!sys::path::cache_directory(path))
        return "";
      else
        sys::path::append(path, "auxid");
      sys::path::append(path, "table");
      return path.str().str();
    }

    // From the branch that has nothing else. git is needed anyway to get what is in the table.
    auto fetch(const std::string &source) -> std::string
    {
      const auto git = av::find_program("git");
      SmallString<128> dir;
      if (!git || sys::fs::createUniqueDirectory("auxid-table", dir))
        return "";
      const std::string log = (dir + "/log.txt").str();
      const std::string repository = (dir + "/git").str();
      av::set_env("GIT_TERMINAL_PROMPT", "0");
      const auto call = [&](const std::vector<StringRef> &args) {
        av::start_log(log);
        return av::run_limited(*git, args, {StringRef(), StringRef(log), StringRef()}, SECONDS) == 0;
      };
      std::string text;
      if (call({*git, "init", "--quiet", "--bare", repository}) &&
          call({*git, "-C", repository, "fetch", "--quiet", "--depth=1", source, BRANCH}) &&
          call({*git, "-C", repository, "show", "FETCH_HEAD:auxid.table"}))
        text = read(log).value_or("");
      sys::fs::remove_directories(dir);
      return text;
    }
  } // namespace

  auto is_newer(StringRef a, StringRef b) -> bool
  {
    VersionTuple x, y;
    return !x.tryParse(a) && !y.tryParse(b) && x > y;
  }

  auto read_table(const std::string &text, std::string &why) -> std::optional<Table>
  {
    // git may have written it with the line ends of Windows.
    std::string plain;
    for (const char c : text)
      if (c != '\r')
        plain += c;
    const auto [body, rest] = StringRef(plain).split(BEGIN);
    const auto [signature, after] = rest.split(END);
    if (rest.empty() || !after.trim().empty() || !is_signed(body, signature))
    {
      why = "is not signed by IASoft";
      return std::nullopt;
    }
    const auto settings = read_toml(body.str(), why);
    if (!settings)
    {
      why = "cannot be read: " + why;
      return std::nullopt;
    }
    Table t;
    t.text = plain;
    std::string format;
    std::map<std::string, std::string> hashes;
    for (const Setting &s : *settings)
    {
      const bool is_package = s.table.starts_with("package ") || s.table.starts_with("versions ") ||
                              (s.table.starts_with("sha256 ") && s.table != "sha256 libauxid");
      if (is_package)
        t.packages.push_back(s);
      else if (s.table == "tools" && s.key == AUXID_VERSION)
        t.supported = s.values;
      else if (s.table == "libauxid" && !s.is_list)
        t.libraries.push_back({s.key, s.values[0], ""});
      else if (s.table == "sha256 libauxid" && !s.is_list)
        hashes[s.key] = s.values[0];
      else if (s.table.empty() && s.key == "format" && !s.is_list)
        format = s.values[0];
      else if (s.table.empty() && s.key == "serial" && !s.is_list && StringRef(s.values[0]).getAsInteger(10, t.serial))
        t.serial = 0;
    }
    for (Library &l : t.libraries)
      l.hash = hashes[l.commit];
    erase_if(t.libraries, [](const Library &l) { return l.hash.size() != 64; });
    if (format != FORMAT || t.serial == 0)
    {
      why = "needs newer tools. Install auxid again";
      return std::nullopt;
    }
    return t;
  }

  auto newest_table(bool look) -> const Table *
  {
    static std::optional<Table> newest;
    static bool is_read = false;
    static bool is_fetched = false;
    const std::string other = setting("AUXID_TABLE");
    if (other == "none" || signers().empty())
      return nullptr;
    std::string why;
    if (!is_read)
    {
      is_read = true;
      if (const auto text = read(cache()))
        newest = read_table(*text, why);
    }
    if (look && !is_fetched)
    {
      is_fetched = true;
      const std::string text = fetch(other.empty() ? SOURCE : other);
      why = "could not be fetched";
      auto now = text.empty() ? std::nullopt : read_table(text, why);
      // An old table has a good signature too. Somebody could offer it to hide what was fixed since.
      const unsigned known = std::max<unsigned>(newest ? newest->serial : 0, AUXID_TABLE_SERIAL);
      if (now && now->serial < known)
      {
        why = "is older than the one that is known already";
        now.reset();
      }
      if (now)
      {
        if (!cache().empty() && (!newest || newest->text != now->text))
          write(cache(), now->text);
        newest = std::move(now);
      }
      else
        errs() << "auxid: the hosted table of versions " << why << ", so "
               << (newest ? "the last good one is used" : "the versions of this release are used") << "\n";
    }
    return newest ? &*newest : nullptr;
  }

  auto project_table(const fs::path &root) -> std::optional<Table>
  {
    std::string why;
    const auto text = read((root / PROJECT_TABLE).string());
    return text ? read_table(*text, why) : std::nullopt;
  }
} // namespace cli
