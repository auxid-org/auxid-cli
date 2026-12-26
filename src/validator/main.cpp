// auxid-validator: the command line.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "agent.hpp"
#include "database.hpp"
#include "hints.hpp"
#include "link.hpp"
#include "modules.hpp"
#include "names.hpp"
#include "paint.hpp"
#include "places.hpp"
#include "rules.hpp"
#include "sanitize.hpp"
#include "system.hpp"

#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendActions.h>
#include <clang/Sema/SemaConsumer.h>
#include <clang/Serialization/ASTReader.h>
#include <clang/Serialization/ModuleFile.h>
#include <clang/Serialization/ModuleManager.h>
#include <clang/Tooling/ArgumentsAdjusters.h>
#include <clang/Tooling/CommonOptionsParser.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <clang/Tooling/Tooling.h>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/InitLLVM.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>

using namespace clang;
using namespace clang::tooling;
namespace fs = std::filesystem;

static llvm::cl::OptionCategory g_category("auxid-validator options");
static llvm::cl::opt<std::string> g_profile("profile",
                                            llvm::cl::desc("Profile of files that do not state one (default: legacy)"),
                                            llvm::cl::init("legacy"), llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_compliance(
    "compliance",
    llvm::cl::desc("Code that is not Rigid C++ compliant, or was not checked: warn, error, or off "
                   "(default: warn)"),
    llvm::cl::init("warn"), llvm::cl::cat(g_category));
static llvm::cl::opt<bool> g_json("json", llvm::cl::desc("Print the results as JSON"), llvm::cl::cat(g_category));
static llvm::cl::opt<bool> g_agent("agent", llvm::cl::desc("Print the results for an AI agent: short and complete"),
                                   llvm::cl::cat(g_category));
static llvm::cl::opt<unsigned> g_limit("limit",
                                       llvm::cl::desc("With --agent, how many reports to print, or 0 for all "
                                                      "(default: 50)"),
                                       llvm::cl::init(50), llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_since(
    "since", llvm::cl::desc("Warn about changes since this git commit that make the validator check less"),
    llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_overlay(
    "overlay", llvm::cl::desc("A file that gives other texts for some files, as for Clang's -ivfsoverlay"),
    llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_keep_modules(
    "keep-modules", llvm::cl::desc("A directory for the modules that the validator compiles, for the next run"),
    llvm::cl::cat(g_category));
static llvm::cl::list<std::string> g_exclude(
    "exclude", llvm::cl::desc("Files or folders of other libraries, which are treated like system headers"),
    llvm::cl::cat(g_category));
static llvm::cl::list<std::string> g_believe(
    "believe", llvm::cl::desc("Files or folders of libraries that are checked in a project of their own"),
    llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_stack(
    "stack", llvm::cl::desc("How much stack a thread has, such as 24K, for the warning 'recursion' (default: 8M)"),
    llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_name("name", llvm::cl::desc("What the command 'names' looks for"), llvm::cl::Hidden,
                                         llvm::cl::cat(g_category));
static llvm::cl::opt<bool> g_broken("broken", llvm::cl::desc("Let 'names' read files that do not compile"),
                                    llvm::cl::Hidden, llvm::cl::cat(g_category));
static llvm::cl::opt<bool> g_verify("verify",
                                    llvm::cl::desc("Fail if a .gen.lean file is out of date, instead of writing it"),
                                    llvm::cl::cat(g_category));
static llvm::cl::opt<bool> g_bv("allow-bv-decide",
                                llvm::cl::desc("Accept proofs that use bv_decide, which trusts compiled code"),
                                llvm::cl::cat(g_category));

static llvm::cl::opt<std::string> g_sanitize(
    "sanitize",
    llvm::cl::desc("Also build with sanitizers and run the tests: address, undefined, thread, or off "
                   "(default: off, and address,undefined when no value is given)"),
    llvm::cl::ValueOptional, llvm::cl::init("off"), llvm::cl::cat(g_category));
static llvm::cl::list<std::string> g_sanitize_cmake(
    "sanitize-cmake", llvm::cl::desc("An argument for CMake when building with sanitizers"), llvm::cl::cat(g_category));
static llvm::cl::list<std::string> g_sanitize_ctest(
    "sanitize-ctest", llvm::cl::desc("An argument for ctest, such as --exclude-regex=name"), llvm::cl::cat(g_category));
// `auxid validate` passes itself, because it knows how to read tests/cases.
static llvm::cl::opt<std::string> g_sanitize_cases("sanitize-cases", llvm::cl::desc("What runs the written cases"),
                                                   llvm::cl::Hidden, llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_sanitize_dir(
    "sanitize-dir", llvm::cl::desc("Build with sanitizers here and keep it, instead of in a temporary directory"),
    llvm::cl::cat(g_category));
static llvm::cl::opt<unsigned> g_inputs(
    "inputs",
    llvm::cl::desc(
        "Try each function that has AU_REQUIRES, AU_ENSURES, AU_EXAMPLE or an AU_INVARIANT to keep with this "
        "many generated inputs, without running it. The default is 200 with --sanitize, and otherwise 0"),
    llvm::cl::cat(g_category));
static llvm::cl::opt<std::string> g_goals(
    "goals",
    llvm::cl::desc("off: do not warn about functions that do not say what they should do. For projects whose tests "
                   "say it (default: on)"),
    llvm::cl::init("on"), llvm::cl::cat(g_category));
static llvm::cl::opt<bool> g_hints("hints",
                                   llvm::cl::desc("Also let Clang look for likely bugs, in files of every profile. "
                                                  "They are warnings, and need no lifetimes in the code"),
                                   llvm::cl::cat(g_category));
static llvm::cl::opt<unsigned> g_failures(
    "failures",
    llvm::cl::desc("Like --sanitize, and then run the tests up to this many times more. Each time, one call "
                   "that allocates memory or uses the system fails"),
    llvm::cl::init(0), llvm::cl::cat(g_category));
static llvm::cl::opt<unsigned> g_orders(
    "orders",
    llvm::cl::desc("Like --sanitize=thread, and then run the tests this many times more. Each time, threads "
                   "pause at other places, so that they meet in unusual orders"),
    llvm::cl::init(0), llvm::cl::cat(g_category));
static llvm::cl::opt<unsigned> g_sanitize_timeout("sanitize-timeout",
                                                  llvm::cl::desc("Seconds for each test (default: 300)"),
                                                  llvm::cl::init(300), llvm::cl::cat(g_category));

namespace
{
  // Every #include of a file outside the system headers, and where.
  using Includes = std::vector<std::pair<SourceLocation, std::string>>;

  struct Consumer : SemaConsumer
  {
    Consumer(CompilerInstance &ci, av::Results &results, const av::Options &options, const av::Written &written,
             const Includes &includes)
        : ci(ci), results(results), options(options), written(written), includes(includes)
    {
    }

    CompilerInstance &ci;
    av::Results &results;
    const av::Options &options;
    const av::Written &written;
    const Includes &includes;
    Sema *sema = nullptr;

    void InitializeSema(Sema &s) override
    {
      sema = &s;
    }

    void ForgetSema() override
    {
      sema = nullptr;
    }

    // Last, because Clang only reads the parts of a module that somebody asks for.
    auto check_builtins(av::Unit &unit) -> void
    {
      if (!ci.getASTReader())
        return;
      // The number of a builtin function comes from the module, and the name for it from this Clang.
      const Builtin::Context &builtins = unit.ctx.BuiltinInfo;
      for (const auto &name : unit.ctx.Idents)
        if (const unsigned id = name.second->getBuiltinID(); id != 0 && builtins.getName(id) != name.first())
        {
          unit.error(ci.getSourceManager().getLocForStartOfFile(ci.getSourceManager().getMainFileID()), "module",
                     "the Clang that made the modules has another number for the builtin function '" +
                         name.first().str() +
                         "', so nothing in them can be trusted. Build them with the Clang of the validator");
          return;
        }
    }

    // A module compiled without __auxid_validator__ has lost its annotations, and nothing else would show it.
    auto check_modules(av::Unit &unit) -> void
    {
      struct Macros : ASTReaderListener
      {
        bool defined = false;

        auto ReadPreprocessorOptions(const PreprocessorOptions &o, StringRef, bool, bool, std::string &)
            -> bool override
        {
          for (const auto &[macro, undefined] : o.Macros)
            defined = defined || (!undefined && StringRef(macro).starts_with("__auxid_validator__"));
          return false;
        }
      };

      const auto reader = ci.getASTReader();
      if (!reader)
        return;
      for (const serialization::ModuleFile &m : reader->getModuleManager())
      {
        // Clang does not notice this for C++20 modules, and lines and lifetimes would be those of old code.
        std::error_code failed;
        const auto source = m.OriginalSourceFileName.empty() ? fs::file_time_type::min()
                                                             : fs::last_write_time(m.OriginalSourceFileName, failed);
        std::error_code missing;
        const auto built = fs::last_write_time(m.FileName.str().str(), missing);
        if (!failed && !missing && source > built)
          unit.error(ci.getSourceManager().getLocForStartOfFile(ci.getSourceManager().getMainFileID()), "module",
                     "the module '" + (m.ModuleName.empty() ? m.FileName.str().str() : m.ModuleName) +
                         "' is older than its source file, so this would check old code. Build the project again");
        Macros macros;
        ASTReader::readASTFileControlBlock(m.FileName.str(), ci.getFileManager(), ci.getModuleCache(),
                                           ci.getPCHContainerReader(), false, macros, false);
        if (!macros.defined)
          unit.error(ci.getSourceManager().getLocForStartOfFile(ci.getSourceManager().getMainFileID()), "module",
                     "the module '" + (m.ModuleName.empty() ? m.FileName.str().str() : m.ModuleName) +
                         "' was compiled without -D__auxid_validator__, so its lifetimes are "
                         "missing. Use a separate build directory that defines it");
      }
    }

    void HandleTranslationUnit(ASTContext &ctx) override
    {
      if (ci.getDiagnostics().hasErrorOccurred() || !sema)
        return; // Clang has already said why, and the tool fails.
      av::Unit unit(ctx, *sema, ci.getCodeGenOpts(), results, options);
      check_modules(unit);
      const unsigned before = results.errors();
      av::check_unit(unit);
      av::check_logic(unit);
      av::check_written(unit, written);
      av::check_shipped(unit, ci);
      av::find_unmarked(unit);
      av::record_unit(unit);
      check_builtins(unit);
      for (const auto &[loc, file] : includes)
        unit.source(loc).includes.insert(file);
      if (const auto reader = ci.getASTReader())
        for (const serialization::ModuleFile &m : reader->getModuleManager())
          if (!m.OriginalSourceFileName.empty())
            unit.source(ci.getSourceManager().getLocForStartOfFile(ci.getSourceManager().getMainFileID()))
                .includes.insert(m.OriginalSourceFileName);
      if (options.find_promises)
        av::find_promises(unit);
      if (options.find_failures)
        av::find_failures(unit);
      if (options.compliance != av::Compliance::Off)
        av::check_compliance(unit);
      else
        unit.source(ci.getSourceManager().getLocForStartOfFile(ci.getSourceManager().getMainFileID()));
      // Definitions of code that failed the checks would claim more than is known.
      if (options.emit_lean && results.errors() == before)
        av::emit_unit(unit);
      if (options.inputs != 0)
        av::try_inputs(unit);
    }
  };

  // What Clang says about an attribute that it leaves out of the syntax tree.
  constexpr unsigned IGNORED[] = {diag::warn_unknown_attribute_ignored,
                                  diag::warn_unknown_attribute_ignored_suggestion,
                                  diag::warn_attribute_ignored,
                                  diag::warn_attribute_form_ignored,
                                  diag::warn_unhandled_ms_attribute_ignored,
                                  diag::warn_declspec_attribute_ignored};

  // A conversion nobody wrote, after which the number may be another. Left out: a changed sign, which correct code has
  // everywhere, and a double that becomes a float, which only loses digits.
  constexpr unsigned NARROWS[] = {diag::warn_impcast_integer_precision,
                                  diag::warn_impcast_integer_precision_constant,
                                  diag::warn_impcast_integer_precision_on_negation,
                                  diag::warn_impcast_integer_64_32,
                                  diag::warn_impcast_bitfield_precision_constant,
                                  diag::warn_impcast_float_integer,
                                  diag::warn_impcast_float_to_integer,
                                  diag::warn_impcast_float_to_integer_zero,
                                  diag::warn_impcast_float_to_integer_out_of_range,
                                  diag::warn_impcast_literal_float_to_integer,
                                  diag::warn_impcast_literal_float_to_integer_out_of_range};

  // Turns on what Strict needs to hear, from `loc` on.
  auto listen(DiagnosticsEngine &diags, SourceLocation loc) -> void
  {
    for (const unsigned id : IGNORED)
      diags.setSeverity(id, diag::Severity::Warning, loc);
    for (const unsigned id : NARROWS)
      diags.setSeverity(id, diag::Severity::Warning, loc);
  }

  struct Pragmas : PPCallbacks
  {
    Pragmas(DiagnosticsEngine &diags, SourceManager &sm, const av::Options &options, av::Written &written,
            Includes &includes)
        : diags(diags), sm(sm), options(options), written(written), includes(includes)
    {
    }

    DiagnosticsEngine &diags;
    SourceManager &sm;
    const av::Options &options;
    av::Written &written;
    Includes &includes;

    // Clang calls this after it did what the pragma says, which may have been to keep quiet.
    void PragmaDiagnostic(SourceLocation loc, StringRef, diag::Severity, StringRef) override
    {
      listen(diags, loc);
    }

    // Does what #pragma GCC system_header at the top of an excluded file would do.
    void FileChanged(SourceLocation loc, FileChangeReason reason, SrcMgr::CharacteristicKind kind, FileID) override
    {
      if (reason != EnterFile || kind != SrcMgr::C_User || options.exclude.empty() || !loc.isFileID())
        return;
      const FileID id = sm.getFileID(loc);
      const auto file = sm.getFileEntryRefForID(id);
      if (id != sm.getMainFileID() && file && av::is_in(av::shorten(file->getName().str()), options.exclude))
        sm.AddLineNote(sm.getLocForStartOfFile(id), 2, -1, false, false, SrcMgr::C_System); // The next line is 2.
    }

    void InclusionDirective(SourceLocation loc, const Token &, StringRef, bool, CharSourceRange,
                            OptionalFileEntryRef file, StringRef, StringRef, const clang::Module *, bool,
                            SrcMgr::CharacteristicKind kind) override
    {
      if (file && kind == SrcMgr::C_User && !sm.isInSystemHeader(loc))
        includes.emplace_back(loc, file->getName().str());
    }

    void PragmaDirective(SourceLocation loc, PragmaIntroducerKind) override
    {
      written.pragmas.push_back(loc);
    }
  };

  // Clang drops attributes that it does not know, and only a warning is left of them.
  struct UnknownAttributes : DiagnosticConsumer
  {
    UnknownAttributes(std::unique_ptr<DiagnosticConsumer> next, bool quiet, av::Written &written)
        : next(std::move(next)), quiet(quiet), written(written)
    {
    }

    std::unique_ptr<DiagnosticConsumer> next;
    bool quiet;
    av::Written &written;

    void BeginSourceFile(const LangOptions &lang, const Preprocessor *pp) override
    {
      next->BeginSourceFile(lang, pp);
    }

    void EndSourceFile() override
    {
      next->EndSourceFile();
    }

    void HandleDiagnostic(DiagnosticsEngine::Level level, const Diagnostic &d) override
    {
      if (llvm::is_contained(IGNORED, d.getID()))
      {
        llvm::SmallString<64> text;
        d.FormatDiagnostic(text);
        const StringRef name = StringRef(text).split("'").second.split("'").first;
        written.unknown.emplace_back(d.getLocation(), "'" + name.str() + "'");
        return;
      }
      if (llvm::is_contained(NARROWS, d.getID()))
      {
        llvm::SmallString<128> text;
        d.FormatDiagnostic(text);
        written.narrowed.emplace(d.getLocation(), text.str().str());
        return;
      }
      if (quiet && level <= DiagnosticsEngine::Warning)
        return;
      DiagnosticConsumer::HandleDiagnostic(level, d);
      next->HandleDiagnostic(level, d);
    }
  };

  struct Action : ASTFrontendAction
  {
    Action(av::Results &results, const av::Options &options) : results(results), options(options)
    {
    }

    av::Results &results;
    const av::Options &options;
    av::Written written;
    Includes includes;

    auto CreateASTConsumer(CompilerInstance &ci, StringRef) -> std::unique_ptr<ASTConsumer> override
    {
      ci.getPreprocessor().addPPCallbacks(
          std::make_unique<Pragmas>(ci.getDiagnostics(), ci.getSourceManager(), options, written, includes));
      DiagnosticsEngine &diags = ci.getDiagnostics();
      listen(diags, {});
      diags.setDiagnosticGroupWarningAsError("unknown-attributes", false);
      diags.setDiagnosticGroupWarningAsError("ignored-attributes", false);
      for (const char *group : {"implicit-int-conversion", "constant-conversion", "shorten-64-to-32",
                                "bitfield-constant-conversion", "float-conversion", "literal-conversion"})
        diags.setDiagnosticGroupWarningAsError(group, false);
      const bool quiet = diags.getIgnoreAllWarnings();
      diags.setIgnoreAllWarnings(false);
      if (diags.ownsClient())
        diags.setClient(new UnknownAttributes(diags.takeClient(), quiet, written));
      return std::make_unique<Consumer>(ci, results, options, written, includes);
    }
  };

  // Turns off all warnings. Only the one about large frames stays an error if it is one for the project, because the
  // validator asks for that.
  auto without_warnings(CommandLineArguments args, StringRef) -> CommandLineArguments
  {
    bool shown = true; // Clang shows it without a flag too.
    bool named = false;
    bool never = false;
    bool all = false;
    for (const std::string &arg : args)
      if (arg == "-Werror=frame-larger-than")
      {
        shown = named = true;
        never = false;
      }
      else if (arg == "-Wno-error=frame-larger-than")
      {
        named = false;
        never = true;
      }
      else if (arg == "-Wno-frame-larger-than" || arg == "-Wno-everything")
        shown = named = false;
      else if (arg == "-Wframe-larger-than" || arg == "-Weverything")
        shown = true;
      else if (arg == "-Werror" || arg == "-Wno-error")
        all = arg == "-Werror";
    std::vector<std::string> own = {"-Wno-everything"};
    // -w leaves only what is an error by its name.
    if (shown && (named || (all && !never && !llvm::is_contained(args, "-w"))))
      own.push_back("-Werror=frame-larger-than");
    return getInsertArgumentAdjuster(own, ArgumentInsertPosition::END)(args, "");
  }

  // A build command can name files from its own directory, which says nothing to somebody in another one. Clang names
  // headers after these paths too.
  auto complete_paths(CommandLineArguments args, StringRef source, const fs::path &here, const fs::path &start)
      -> CommandLineArguments
  {
    std::error_code failed;
    if (here.empty() || fs::equivalent(here, start, failed))
      return args;
    const auto complete = [&](StringRef path) {
      const fs::path p = path.str();
      if (path.empty() || p.is_absolute() || !fs::exists(here / p, failed))
        return path.str();
      const fs::path full = (here / p).lexically_normal();
      // Not the same if a directory before a .. is a link.
      return (fs::equivalent(full, here / p, failed) ? full : here / p).string();
    };
    for (size_t i = 1; i < args.size(); ++i)
    {
      const StringRef arg = args[i];
      for (const StringRef option : {"-isystem", "-iquote", "-idirafter", "-include", "-I", "-F"})
        if (arg == option && i + 1 < args.size())
        {
          ++i;
          args[i] = complete(args[i]);
          break;
        }
        else if (arg.starts_with(option) && arg != option && !arg.starts_with("-include-"))
        {
          args[i] = option.str() + complete(arg.drop_front(option.size()));
          break;
        }
      if (args[i] == source || (!arg.starts_with("-") && av::file_name(args[i]) == av::file_name(source.str())))
        args[i] = complete(args[i]);
    }
    return args;
  }

  // One of the ways in which a file is compiled.
  class OneCommand final : public CompilationDatabase
  {
    CompileCommand m_command;

public:
    explicit OneCommand(CompileCommand command) : m_command(std::move(command))
    {
    }

    auto getCompileCommands(StringRef) const -> std::vector<CompileCommand> override
    {
      return {m_command};
    }
  };

  struct Factory : FrontendActionFactory
  {
    Factory(av::Results &results, const av::Options &options) : results(results), options(options)
    {
    }

    av::Results &results;
    const av::Options &options;

    auto create() -> std::unique_ptr<FrontendAction> override
    {
      return std::make_unique<Action>(results, options);
    }
  };

  auto print(const av::Results &r) -> void
  {
    if (g_json)
    {
      llvm::json::Array diagnostics;
      for (const auto &d : r.diagnostics)
      {
        llvm::json::Array notes;
        for (const auto &n : d.notes)
          notes.push_back(llvm::json::Object{{"file", n.file}, {"line", n.line}, {"text", n.text}});
        llvm::json::Object problem{
            {"file", d.file}, {"line", d.line}, {"column", d.column},     {"severity", d.error ? "error" : "warning"},
            {"rule", d.rule}, {"text", d.text}, {"function", d.function}, {"notes", std::move(notes)}};
        if (d.offer)
        {
          const auto list = [](const std::vector<av::Insertion> &all) {
            llvm::json::Array out;
            for (const av::Insertion &i : all)
              out.push_back(llvm::json::Object{{"file", i.file}, {"offset", i.offset}, {"text", i.text}});
            return out;
          };
          llvm::json::Array sources;
          for (const auto &[name, edits] : d.offer->sources)
            sources.push_back(llvm::json::Object{{"parameter", name}, {"insert", list(edits)}});
          llvm::json::Array returned;
          for (const auto &[name, edits] : d.offer->results)
            returned.push_back(llvm::json::Object{{"function", name}, {"insert", list(edits)}});
          problem["offer"] = llvm::json::Object{{"lifetime", d.offer->name},
                                                {"insert", list(d.offer->always)},
                                                {"sources", std::move(sources)},
                                                {"results", std::move(returned)}};
        }
        diagnostics.push_back(std::move(problem));
      }
      llvm::json::Object files;
      for (const auto &[file, s] : r.sources)
        files[file] = llvm::json::Object{{"profile", av::profile_name(s.profile)},
                                         {"stated", s.stated},
                                         {"includes", llvm::json::Array(s.includes)}};
      llvm::json::Object refused;
      for (const auto &[name, reasons] : r.refused)
        refused[name] = llvm::json::Array(reasons);
      llvm::json::Array trusted;
      for (const auto &t : r.trusted)
        trusted.push_back(llvm::json::Object{{"where", t.where}, {"what", t.what}, {"reason", t.reason}});
      llvm::json::Object library;
      for (const auto &[name, worst] : r.library)
        library[name] = worst ? "assumed the worst" : "values only";
      llvm::outs() << llvm::formatv("{0:2}\n", llvm::json::Value(llvm::json::Object{
                                                   {"diagnostics", std::move(diagnostics)},
                                                   {"files", std::move(files)},
                                                   {"strict_functions_checked", static_cast<int64_t>(r.checked.size())},
                                                   {"strict_functions", llvm::json::Array(r.checked)},
                                                   {"strict_functions_refused", std::move(refused)},
                                                   {"trusted", std::move(trusted)},
                                                   {"trusted_library", std::move(library)},
                                                   {"believed", llvm::json::Array(r.believed)},
                                                   {"proven", llvm::json::Array(r.proven)}}));
      return;
    }
    for (const auto &d : r.diagnostics)
    {
      llvm::outs() << d.file << ":" << d.line << ":" << d.column << ": "
                   << av::paint(d.error ? av::Color::Red : av::Color::Yellow, d.error ? "error" : "warning") << ": "
                   << av::paint(av::Color::Bold, d.text) << " " << av::paint(av::Color::Dim, "[" + d.rule + "]")
                   << "\n";
      constexpr size_t MOST = 10; // --json has them all.
      for (size_t i = 0; i < d.notes.size() && i < MOST; ++i)
        llvm::outs() << d.notes[i].file << ":" << d.notes[i].line << ": note: " << d.notes[i].text << "\n";
      if (d.notes.size() > MOST)
        llvm::outs() << d.file << ": note: and " << d.notes.size() - MOST << " more\n";
    }
  }

  auto read(const std::string &path) -> std::optional<std::string>
  {
    auto file = llvm::MemoryBuffer::getFile(path);
    return file ? std::optional((*file)->getBuffer().str()) : std::nullopt;
  }

  auto write(const std::string &path, const std::string &text) -> bool
  {
    std::error_code ec;
    llvm::raw_fd_ostream out(path, ec);
    if (ec)
    {
      llvm::errs() << "cannot write " << path << ": " << ec.message() << "\n";
      return false;
    }
    out << text;
    return true;
  }

  auto stem_of(const std::string &source) -> std::string
  {
    return fs::path(source).replace_extension().string();
  }

  // Writes the .gen.lean files, or checks that they are current.
  auto update_lean(const av::Results &r) -> bool
  {
    bool ok = true;
    for (const auto &[source, text] : r.lean)
    {
      const std::string path = stem_of(source) + ".gen.lean";
      const auto old = read(path);
      if (old == text)
        continue;
      if (g_verify)
      {
        llvm::outs() << path << ": error: out of date. Run 'auxid-validator emit-lean' [lean-stale]\n";
        ok = false;
      }
      else if (write(path, text))
        llvm::outs() << "wrote " << path << "\n";
      else
        ok = false;
    }
    return ok;
  }

  auto run(const std::string &program, std::vector<std::string> args, const std::string &lean_path,
           std::optional<StringRef> output = std::nullopt, unsigned seconds = 0) -> int
  {
    const auto found = av::find_program(program);
    if (!found)
    {
      llvm::errs() << "'" << program << "' was not found. Proofs need Lean: https://lean-lang.org\n";
      return 127;
    }
    av::set_env("LEAN_PATH", lean_path);
    args.insert(args.begin(), program);
    std::vector<StringRef> refs(args.begin(), args.end());
    llvm::outs().flush();
    return av::run_limited(*found, refs, {std::nullopt, output, std::nullopt}, seconds);
  }

  // Checks the proofs with nanoda, a kernel written independently of Lean's, so that a bug in one is not enough
  // to accept a false proof. It is given the permitted axioms and refuses any other.
  auto cross_check(const std::string &module, const std::vector<std::string> &names, const std::string &pin,
                   const std::string &dir) -> bool
  {
    const std::string prefix = dir + "/prefix";
    if (run("lean", {pin, "--print-prefix"}, dir, StringRef(prefix)) != 0)
      return false;
    const std::string bin = StringRef(read(prefix).value_or("")).trim().str() + "/bin/";
    const std::string exported = dir + "/export";
    std::vector<std::string> args = {module, "--"};
    for (const auto &n : names)
      args.push_back(n);
    if (run(bin + "leanexport" + av::EXE, args, dir, StringRef(exported)) != 0)
      return false;
    const llvm::json::Value config =
        llvm::json::Object{{"export_file_path", exported},
                           {"use_stdin", false},
                           {"permitted_axioms", llvm::json::Array{"propext", "Classical.choice", "Quot.sound"}},
                           {"unpermitted_axiom_hard_error", true},
                           {"nat_extension", true},
                           {"string_extension", true},
                           {"print_success_message", false}};
    std::string text;
    llvm::raw_string_ostream(text) << config;
    return write(dir + "/nanoda.json", text) && run(bin + "nanoda_bin" + av::EXE, {dir + "/nanoda.json"}, dir) == 0;
  }

  // Lets Lean look for a proof of `name`, and compiles it into a module of its own. `why` says why there is none.
  // `by_hand` is the text of the proof file.
  auto prove_alone(const std::string &name, const std::string &base, const std::optional<std::string> &by_hand,
                   size_t number, size_t attempt, const std::string &pin, const std::string &dir, std::string &why)
      -> bool
  {
    // Lean limits some of its steps but not all, so a search without a result usually ends here. If the proof file may
    // have the proof under a shorter name, Lean only has to load it, and a busy computer gets more time for that.
    const std::string last = StringRef(name).rsplit('.').second.str() + ".proof";
    const unsigned minutes = by_hand && StringRef(*by_hand).contains(last) ? 3 : 1;
    const std::string module = base + ".auto" + std::to_string(number);
    const std::string file = dir + "/" + module + ".lean";
    // A file of its own. A run that is stopped may leave half an answer, or on Windows keep its file for a moment.
    const std::string said = dir + "/said" + std::to_string(number) + "-" + std::to_string(attempt);
    if (!write(said, ""))
    {
      why = "nothing could be written to " + dir;
      return false;
    }
    std::string text = "import AuxidAuto\nimport \u00ab" + base + ".gen\u00bb\n";
    if (by_hand)
      text += "import \u00ab" + base + ".proof\u00bb\n";
    // The last line fails if there is no proof, and then there is no module.
    text +=
        "auxid_prove " + name + (g_bv ? " bv_decide" : "") + "\nexample : " + name + ".Spec := " + name + ".proof\n";
    if (!write(file, text))
    {
      why = "nothing could be written to " + dir;
      return false;
    }
    const int code = run("lean", {pin, "--root=" + dir, "-o", dir + "/" + module + ".olean", file}, dir,
                         StringRef(said), minutes * 60);
    if (code == 0)
      return true;
    std::string shown = StringRef(name).substr(StringRef(name).starts_with("Cpp.") ? 4 : 0).str();
    for (size_t at = 0; (at = shown.find('.', at)) != std::string::npos; at += 2)
      shown.replace(at, 1, "::");
    const std::string answer = read(said).value_or("");
    const auto [first, rest] = StringRef(answer).split('\n');
    if (first.starts_with("wrong for "))
      why = "'" + shown + "' does not do what it promises, or something undefined, " + first.drop_front(6).str();
    else
    {
      why = "no proof was found for '" + shown + "'. Write the theorem " + name +
            ".proof in the .proof.lean file, or " + "make its conditions simpler";
      if (first == "true for bv_decide")
        why += ". It is true according to bv_decide, which trusts compiled code. --allow-bv-decide accepts that";
      else if (code == -2)
        why += ". The search was stopped after " + std::string(minutes == 1 ? "a minute" : "3 minutes") +
               ", so there can still be one";
    }
    return false;
  }

  // Compiles the generated definitions and the proofs, then checks the proofs from outside.
  auto prove(const av::Results &r) -> bool
  {
    const std::string lean = av::lean_dir();
    const std::string version = av::lean_version();
    if (version.empty())
    {
      llvm::errs() << "the version of Lean is missing next to " << lean << "\n";
      return false;
    }
    const std::string pin = "+" + version;
    // leanexport starts lean again without a version, which would be the default of elan, or none.
    av::set_env("ELAN_TOOLCHAIN", version);

    bool ok = true;
    for (const auto &[source, text] : r.lean)
    {
      const std::string stem = stem_of(source);
      const std::string base = fs::path(stem).filename().string();
      const auto &names = r.lean_names.at(source);

      // A fresh directory each time, so no stale file can be picked up.
      llvm::SmallString<128> dir;
      if (llvm::sys::fs::createUniqueDirectory("auxid-prove", dir))
      {
        llvm::errs() << "cannot create a temporary directory\n";
        return false;
      }
      const std::string out = dir.str().str();
      const auto olean = [&](const std::string &m) { return out + "/" + m + ".olean"; };
      const auto finish = [&](bool good) {
        llvm::sys::fs::remove_directories(dir);
        ok = ok && good;
      };

      const std::string here = fs::absolute(stem).parent_path().string();
      const auto compile = [&](const std::string &from, const std::string &module, const std::string &file) {
        return run("lean", {pin, "--root=" + from, "-o", olean(module), file}, out) == 0;
      };
      if (!compile(lean, "Auxid", lean + "/Auxid.lean") || !compile(here, base + ".gen", stem + ".gen.lean"))
      {
        llvm::outs() << stem << ".gen.lean: error: Lean cannot read the generated definitions. "
                     << "This is a problem in the validator or its Lean setup [lean-setup]\n";
        finish(false);
        continue;
      }
      const std::optional<std::string> by_hand = read(stem + ".proof.lean");
      if (by_hand && !compile(here, base + ".proof", stem + ".proof.lean"))
      {
        llvm::outs() << stem << ".proof.lean: error: the proof does not hold for this code [unproven]\n";
        finish(false);
        continue;
      }
      // What nobody proved by hand, unless the proof file has it under a shorter name.
      std::vector<std::string> modules = {base + ".gen"};
      if (by_hand)
        modules.push_back(base + ".proof");
      bool found = true;
      bool ready = false;
      size_t attempt = 0;
      for (const auto &n : names)
      {
        if (by_hand && StringRef(*by_hand).contains(n + ".proof"))
          continue;
        if (!std::exchange(ready, true) && !compile(lean, "AuxidAuto", lean + "/AuxidAuto.lean"))
          break;
        std::string why;
        if (!prove_alone(n, base, by_hand, modules.size(), attempt++, pin, out, why))
        {
          llvm::outs() << source << ": error: " << why << " [unproven]\n";
          found = false;
        }
        else
          modules.push_back(base + ".auto" + std::to_string(modules.size()));
      }
      if (!found)
      {
        finish(false);
        continue;
      }
      // One module that has all of them.
      std::string everything;
      for (const auto &m : modules)
        everything += "import \u00ab" + m + "\u00bb\n";
      const std::string all = base + ".all";
      if (!write(out + "/all.lean", everything) || !compile(out, all, out + "/all.lean"))
      {
        finish(false);
        continue;
      }
      modules.push_back(all);
      std::vector<std::string> args = {pin,           "--run", lean + "/AuxidCheck.lean",
                                       base + ".gen", all,     g_bv ? "true" : "false"};
      args.insert(args.end(), names.begin(), names.end());
      const bool audited = run("lean", args, out) == 0;
      // Lean's own checker runs every proof through the kernel again, in case a proof file bypassed it.
      std::vector<std::string> replay = {pin};
      for (const auto &m : modules)
        replay.push_back("\u00ab" + m + "\u00bb");
      const bool replayed = run("leanchecker", replay, out) == 0;
      if (!replayed)
        llvm::outs() << stem << ".proof.lean: error: Lean's kernel rejected it [unproven]\n";
      // bv_decide adds an axiom of its own, which nanoda is not told to permit.
      bool crossed = true;
      std::vector<std::string> theorems;
      for (const auto &n : names)
      {
        theorems.push_back(n + ".proof");
        if (StringRef(text).contains("def " + n + ".Possible :"))
          theorems.push_back(n + ".possible");
      }
      if (audited && replayed && !g_bv)
      {
        crossed = cross_check("\u00ab" + all + "\u00bb", theorems, pin, out);
        llvm::outs() << (crossed
                             ? "checked by Lean's kernel and by nanoda\n"
                             : stem + ".proof.lean: error: the second kernel, nanoda, did not accept it [unproven]\n");
      }
      finish(audited && replayed && crossed);
    }
    return ok;
  }

  auto report(const av::Results &r) -> void
  {
    if (g_json) // Already part of what print() wrote.
      return;
    llvm::outs() << "\nTrusted code (" << r.trusted.size() << "):\n";
    for (const auto &t : r.trusted)
      llvm::outs() << "  " << t.where << ": " << t.what << ": " << t.reason << "\n";
    llvm::outs() << "\nLibrary functions trusted without a rule of their own (" << r.library.size() << "):\n";
    for (const auto &[name, worst] : r.library)
      llvm::outs() << "  " << name << ": " << (worst ? "assumed the worst about borrows" : "values only") << "\n";
    llvm::outs() << "\nFunctions that need a proof (" << r.proven.size() << "):\n";
    for (const auto &n : r.proven)
      llvm::outs() << "  " << n << "\n";
  }

  // What to build again with sanitizers: the project, if there is a build directory, or else the files given.
  auto sanitize_options(const CommonOptionsParser &parsed, bool fixed_flags, const std::vector<std::string> &builds)
      -> av::SanitizeOptions
  {
    av::SanitizeOptions o;
    o.kinds = g_sanitize.empty() ? "address,undefined" : g_sanitize.getValue();
    o.cmake_args = {g_sanitize_cmake.begin(), g_sanitize_cmake.end()};
    o.ctest_args = {g_sanitize_ctest.begin(), g_sanitize_ctest.end()};
    o.keep_dir = g_sanitize_dir;
    o.cases = g_sanitize_cases;
    o.seconds = g_sanitize_timeout;
    o.failures = g_failures;
    o.orders = g_orders;
    for (const auto &f : parsed.getSourcePathList())
      o.files.push_back(fs::absolute(f).string());
    if (fixed_flags)
    {
      for (const CompileCommand &c : const_cast<CommonOptionsParser &>(parsed).getCompilations().getCompileCommands(
               parsed.getSourcePathList().front()))
        for (size_t i = 1; i + 1 < c.CommandLine.size(); ++i) // Between the program and the file.
          o.flags.push_back(c.CommandLine[i]);
      return o;
    }
    if (!builds.empty())
      o.build_dir = builds.front();
    // Without -p, the build directory was found next to the first file or above it.
    for (fs::path d = fs::path(o.files.front()).parent_path(); o.build_dir.empty(); d = d.parent_path())
      if (fs::exists(d / "compile_commands.json"))
        o.build_dir = fs::canonical(d / "compile_commands.json").parent_path().string();
      else if (d == d.parent_path())
        break;
    if (o.build_dir.empty())
      o.build_dir = ".";
    return o;
  }

  auto explain(const std::vector<std::string> &names) -> int
  {
    const auto print = [](const av::Rule &r) {
      llvm::outs() << r.name << "\n  " << r.why << "\n  Fix: " << r.fix << "\n";
    };
    int code = 0;
    if (names.empty())
      for (const av::Rule &r : av::rules())
        print(r);
    for (const std::string &name : names)
      if (const av::Rule *r = av::find_rule(name))
        print(*r);
      else
      {
        llvm::errs() << "there is no rule '" << name << "'. 'auxid-validator explain' lists all of them\n";
        code = 2;
      }
    return code;
  }

  constexpr const char *USAGE = "usage: auxid-validator <command> [options] <files> [-- compiler flags]\n"
                                "\n"
                                "  check      check every file against its profile\n"
                                "  emit-lean  also write the .gen.lean files\n"
                                "  prove      also run Lean and check the proofs\n"
                                "  report     also list trusted code and what needs a proof\n"
                                "  explain    say what rules want: auxid-validator explain [rule...]\n"
                                "\n"
                                "  --agent    short output for AI agents\n"
                                "  --since=COMMIT  warn about changes that make the validator check less\n"
                                "  --compliance=error fails for code that is not Rigid C++ compliant or not checked\n"
                                "  --sanitize also builds the project with sanitizers in a temporary directory and\n"
                                "             runs its tests\n";
} // namespace

auto main(int argc, const char **argv) -> int
{
  const llvm::InitLLVM init(argc, argv); // On Windows, it also makes the arguments UTF-8.
  (void) av::shorten(".");               // It remembers where it is, and Clang goes to other directories later.
  const std::string command = argc > 1 ? argv[1] : "";
  if (command == "explain")
    return explain({argv + 2, argv + argc});
  if (command != "check" && command != "emit-lean" && command != "prove" && command != "report" &&
      command != "names") // For `auxid edit`.
  {
    llvm::errs() << USAGE;
    return 2;
  }
  std::vector<const char *> args = {argv[0]};
  args.insert(args.end(), argv + 2, argv + argc);
  const bool fixed_flags = std::any_of(argv, argv + argc, [](const char *a) { return StringRef(a) == "--"; });

  // Clang takes one -p, so several become a directory that has the commands of all.
  std::vector<std::string> builds;
  std::string joined;
  std::string build_option;
  if (!fixed_flags)
  {
    std::vector<const char *> others;
    for (size_t i = 0; i < args.size(); ++i)
    {
      const StringRef a = args[i];
      if ((a == "-p" || a == "--p") && i + 1 < args.size())
        builds.emplace_back(args[++i]);
      else if (a.starts_with("-p=") || a.starts_with("--p="))
        builds.push_back(a.split('=').second.str());
      else
        others.push_back(args[i]);
    }
    if (!builds.empty())
    {
      std::string why;
      const auto dir = av::join_builds(builds, why);
      if (!dir)
      {
        llvm::errs() << "auxid-validator: " << why << "\n";
        return 2;
      }
      joined = *dir;
      build_option = "-p=" + (joined.empty() ? builds.front() : joined);
      others.insert(others.begin() + 1, build_option.c_str());
      args = std::move(others);
    }
  }
  int count = static_cast<int>(args.size());
  auto parsed = CommonOptionsParser::create(count, args.data(), g_category);
  if (!joined.empty())
    llvm::sys::fs::remove_directories(joined); // It was read as a whole.
  if (!parsed)
  {
    llvm::errs() << llvm::toString(parsed.takeError());
    return 2;
  }

  av::Options options;
  options.emit_lean = command == "emit-lean" || command == "prove";
  if (g_profile == "strict")
    options.default_profile = av::Profile::Strict;
  else if (g_profile == "standard")
    options.default_profile = av::Profile::Standard;
  else if (g_profile != "legacy")
  {
    llvm::errs() << "--profile must be strict, standard or legacy. A trusted file says so itself, with a reason\n";
    return 2;
  }

  if (builds.size() > 1 && g_sanitize != "off")
  {
    llvm::errs() << "auxid-validator: --sanitize builds one project, so give it one -p\n";
    return 2;
  }
  options.exclude = {g_exclude.begin(), g_exclude.end()};
  if (!g_stack.empty())
  {
    const auto size = av::read_size(g_stack);
    if (!size)
    {
      llvm::errs() << "auxid-validator: --stack needs a size, such as 24K, 8M or a number of bytes\n";
      return 2;
    }
    av::g_stack_size = *size;
  }
  options.believe = {g_believe.begin(), g_believe.end()};
  if (g_compliance == "off")
    options.compliance = av::Compliance::Off;
  else if (g_compliance == "error")
    options.compliance = av::Compliance::Error;
  else if (g_compliance != "warn")
  {
    llvm::errs() << "--compliance must be warn, error or off\n";
    return 2;
  }

  if (g_agent && g_json)
  {
    llvm::errs() << "--agent and --json are two forms of the same output. Use one of them\n";
    return 2;
  }

  av::Results results;
  llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> disk = llvm::vfs::getRealFileSystem();
  if (!g_overlay.empty())
  {
    auto text = llvm::MemoryBuffer::getFile(g_overlay);
    disk = text ? llvm::vfs::getVFSFromYAML(std::move(*text), nullptr, g_overlay, nullptr, disk) : nullptr;
    if (!disk)
    {
      llvm::errs() << "auxid-validator: cannot read " << g_overlay << "\n";
      return 2;
    }
  }
  std::vector<std::string> extra = {"-D__auxid_validator__", "-resource-dir", av::resource_dir()};
#if defined(__APPLE__)
  extra.push_back("-isysroot");
  const char *sdk = std::getenv("SDKROOT");
  extra.push_back(sdk ? sdk : "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk");
#endif
  const av::Modules modules(parsed->getCompilations(), parsed->getSourcePathList(), extra, disk,
                            g_overlay.empty() ? g_keep_modules.getValue()
                                              : ""); // Other texts stand there only this once.
  // One source file can be compiled into several programs, so files are told apart by what they are compiled into.
  ArgumentsAdjuster adjust = [](const CommandLineArguments &args, StringRef) { return args; };
  adjust = combineAdjusters(adjust, [&results](const CommandLineArguments &args, StringRef file) {
    results.object = file.str();
    for (size_t i = 0; i + 1 < args.size(); ++i)
      if (args[i] == "-o")
        results.object = args[i + 1];
    results.objects.try_emplace(results.object,
                                av::Object{static_cast<unsigned>(results.objects.size()), "", false, {}, false, ""});
    return args;
  });
  adjust = combineAdjusters(adjust, getClangStripOutputAdjuster());
  adjust = combineAdjusters(adjust, getClangSyntaxOnlyAdjuster());
  adjust = combineAdjusters(adjust, getClangStripDependencyFileAdjuster());
  adjust =
      combineAdjusters(adjust, [disk, start = fs::current_path()](const CommandLineArguments &args, StringRef file) {
        const auto here = disk->getCurrentWorkingDirectory(); // Clang goes to the directory of the command first.
        return complete_paths(args, file, here ? *here : "", start);
      });
  adjust = combineAdjusters(adjust, [&, start = fs::current_path()](const CommandLineArguments &args, StringRef file) {
    const auto here = disk->getCurrentWorkingDirectory();
    return modules.adjust(args, file, here ? *here : start.string(), results.object);
  });
  std::vector<av::HintCommand> hint_commands;
  if (g_hints)
    adjust =
        combineAdjusters(adjust, [&, start = fs::current_path()](const CommandLineArguments &args, StringRef file) {
          const auto here = disk->getCurrentWorkingDirectory();
          hint_commands.push_back({file.str(), here ? *here : start.string(), args});
          return args;
        });
  adjust = combineAdjusters(adjust, getInsertArgumentAdjuster(extra, ArgumentInsertPosition::BEGIN));
  // After the project's own flags, because -Wall -Werror would make an error of any warning.
  adjust = combineAdjusters(adjust, without_warnings);

#if defined(_WIN32) // Both take the place of functions of the system, which works another way there.
  if (g_failures != 0 || g_orders != 0)
  {
    llvm::errs() << "--failures and --orders do not work on Windows yet\n";
    return 2;
  }
#endif
  if (g_failures != 0 && g_sanitize == "off")
    g_sanitize = "";
  if (g_orders != 0)
  {
    const std::string kinds = g_sanitize;
    if (kinds == "off")
      g_sanitize = "thread";
    else if (!llvm::StringRef(kinds).contains("thread"))
      g_sanitize = (kinds.empty() ? "address,undefined" : kinds) + ",thread";
  }
  if (g_goals != "on" && g_goals != "off")
  {
    llvm::errs() << "auxid-validator: --goals is on or off\n";
    return 2;
  }
  options.goals = g_goals == "on";
  options.find_failures = g_failures != 0;
  options.find_promises = g_sanitize != "off";
  options.inputs = g_inputs.getNumOccurrences() != 0 ? g_inputs.getValue() : options.find_promises ? 200 : 0;
  Factory factory(results, options);
  av::Names names(g_name, g_broken);
  // One file at a time, because Clang prints a line for each of them otherwise. An error counts more than a file that
  // was skipped.
  int status = 0;
  const auto containers = std::make_shared<PCHContainerOperations>();
  const auto read = [&](const CompilationDatabase &commands, const std::string &file) {
    ClangTool tool(commands, {file}, containers, disk);
    tool.clearArgumentsAdjusters();
    tool.appendArgumentsAdjuster(adjust);
    const int code = tool.run(command == "names" ? &names.factory() : &factory);
    status = status == 1 || code == 1 ? 1 : std::max(status, code);
  };
  av::Progress progress;
  size_t file_number = 0;
  for (const std::string &file : parsed->getSourcePathList())
  {
    if (!g_agent && !g_json && parsed->getSourcePathList().size() > 1)
      progress.show("checking " + std::to_string(++file_number) + "/" +
                    std::to_string(parsed->getSourcePathList().size()) + " " + av::shorten(file));
    // It can be compiled into several programs.
    const auto commands = parsed->getCompilations().getCompileCommands(getAbsolutePath(file));
    if (commands.size() < 2)
      read(parsed->getCompilations(), file);
    else
      for (const CompileCommand &c : commands)
        read(OneCommand(c), file);
  }
  progress.clear();
  if (status != 0)
    llvm::errs() << modules.failures();
  if (command == "names")
  {
    if (status == 0 || g_broken)
      names.print(llvm::outs());
    return status == 0 || g_broken ? 0 : 2;
  }
  av::SanitizeResult sanitized{true, ""};
  if (status == 0 && g_sanitize != "off")
    sanitized = av::sanitize(results, sanitize_options(*parsed, fixed_flags, builds));
  results.forget_used_templates();
  std::string compared;
  if (status == 0)
  {
    std::map<std::string, std::string> sources;
    std::string dir;
    if (!fixed_flags)
      for (const CompileCommand &c : parsed->getCompilations().getAllCompileCommands())
        if (!c.Output.empty())
        {
          dir = c.Directory;
          sources[(fs::path(c.Output).is_absolute() ? fs::path(c.Output) : fs::path(c.Directory) / c.Output)
                      .lexically_normal()
                      .string()] = c.Filename;
        }
    compared = av::compare_files(results, options, dir, sources);
  }
  av::HintResult hinted{true, ""};
  if (status == 0 && g_hints)
  {
    const char *own = std::getenv("CXX");
    hinted = av::find_hints(results, hint_commands, own && *own ? own : av::clang());
  }
  if (!fixed_flags && !options.believe.empty())
  {
    std::vector<av::BuildCommand> commands;
    for (const CompileCommand &c : parsed->getCompilations().getAllCompileCommands())
      commands.push_back({av::shorten((fs::path(c.Directory) / c.Filename).string()), c.CommandLine});
    std::set<std::string> checked;
    for (const std::string &file : parsed->getSourcePathList())
      checked.insert(av::shorten(file));
    av::check_believed(results, options, commands, checked);
  }
  av::summarize(results, options);
  const std::string not_compared = g_since.getNumOccurrences() == 0 ? "" : av::find_silenced(results, g_since);
  std::stable_sort(results.diagnostics.begin(), results.diagnostics.end(), [](const auto &a, const auto &b) {
    return std::tie(a.file, a.line, a.column) < std::tie(b.file, b.line, b.column);
  });
  const auto skipped = std::count_if(results.sources.begin(), results.sources.end(), [](const auto &s) {
    return s.second.profile == av::Profile::Standard || s.second.profile == av::Profile::Legacy;
  });
  // An agent reads the verdict first, so everything that can still fail has to come before it.
  const bool complete = status == 0 && sanitized.ran && hinted.ran && not_compared.empty();
  bool ok = complete && results.errors() == 0;
  const auto lean = [&]() -> void {
    if (ok && options.emit_lean)
      ok = update_lean(results);
    if (ok && command == "prove")
      ok = prove(results);
  };
  const std::string believed = results.believed.empty() ? ""
                                                        : std::to_string(results.believed.size()) +
                                                              (results.believed.size() == 1 ? " file" : " files") +
                                                              " of other projects believed, not checked";
  if (g_agent)
  {
    av::AgentReport agent;
    const bool tried = ok && options.emit_lean;
    lean();
    const std::string what = command == "prove" ? "proofs: " : "Lean files: ";
    if (tried)
      agent.summaries.push_back(
          what + (ok ? "ok" : "FAILED, as printed above. See auxid-validator explain unproven lean-stale"));
    else if (options.emit_lean)
      agent.summaries.push_back(what + "NOT DONE, because of the problems above");
    agent.failed = tried && !ok;
    agent.limit = g_limit;
    agent.skipped = static_cast<unsigned>(skipped);
    if (status != 0)
      agent.incomplete = "some files could not be parsed, so nothing is known about them. Clang printed why";
    else if (!sanitized.ran)
      agent.incomplete = "the sanitizers did not run, so nothing is known about what happens when the code does";
    else if (!hinted.ran)
      agent.incomplete = "Clang could not look for likely bugs, and printed why";
    else if (!not_compared.empty())
      agent.incomplete = "the changes could not be read: " + not_compared;
    if (!believed.empty())
      agent.summaries.push_back(believed);
    for (const std::string &s :
         {modules.summary(), compared, av::tried_summary(results), sanitized.summary, hinted.summary})
      if (!s.empty())
        agent.summaries.push_back(s);
    av::print_agent(results, agent);
    llvm::outs().flush();
  }
  else
    print(results);
  if (status != 0)
  {
    llvm::errs() << "some files could not be parsed, so nothing is known about them\n";
    return 2;
  }

  if (!sanitized.ran)
  {
    llvm::errs() << "the sanitizers did not run, so nothing is known about what happens when the code does\n";
    return 2;
  }

  if (!hinted.ran)
    return 2;

  if (!not_compared.empty())
  {
    llvm::errs() << "the changes could not be read: " << not_compared << "\n";
    return 2;
  }

  if (!g_agent)
    lean();
  if (command == "report")
    report(results);
  if (!g_json && !g_agent)
  {
    const unsigned errors = results.errors();
    llvm::outs() << (!ok                                       ? av::paint(av::Color::Red, "FAILED")
                     : results.checked.empty() && skipped != 0 ? av::paint(av::Color::Yellow, "NOTHING CHECKED")
                                                               : av::paint(av::Color::Green, "PASSED"))
                 << ": " << results.checked.size() << " Strict functions checked, " << errors << " errors"
                 << (ok || errors != 0    ? ""
                     : command == "prove" ? ", but not everything is proven"
                                          : ", but the Lean files are not up to date")
                 << "\n";
    if (!believed.empty())
      llvm::outs() << believed << "\n";
    if (const std::string built = modules.summary(); !built.empty())
      llvm::outs() << built << "\n";
    if (!compared.empty())
      llvm::outs() << compared << "\n";
    if (const std::string tried = av::tried_summary(results); !tried.empty())
      llvm::outs() << tried << "\n";
    if (!sanitized.summary.empty())
      llvm::outs() << sanitized.summary << "\n";
    if (!hinted.summary.empty())
      llvm::outs() << hinted.summary << "\n";
    if (skipped != 0)
      llvm::outs() << skipped << (skipped == 1 ? " file was" : " files were") << " not borrow checked\n";
  }
  return ok ? 0 : 1;
}
