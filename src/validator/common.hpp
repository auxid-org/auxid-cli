// auxid-validator: what the checker and the Lean emitter share.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#pragma once

#include <clang/AST/ASTContext.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Basic/CodeGenOptions.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Sema/Sema.h>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace clang
{
  class CompilerInstance;
}

namespace av
{
  enum class Profile
  {
    Legacy,
    Standard,
    Strict,
    Trusted,
    System, // The standard library and other system headers.
  };

  auto profile_name(Profile p) -> const char *;

  struct Note
  {
    std::string file;
    unsigned line;
    std::string text;
  };

  // Text to put into a file.
  struct Insertion
  {
    std::string file;
    unsigned offset;
    std::string text;
  };

  // How to write a missing lifetime. The validator does not know which of the sources are right, only which there are.
  struct Offer
  {
    std::string name;              // Of the lifetime, as in the texts. It can also be "static".
    std::vector<Insertion> always; // On the result, or on the class and its field.
    std::vector<std::pair<std::string, std::vector<Insertion>>> sources; // Parameters that it could come from.
    std::vector<std::pair<std::string, std::vector<Insertion>>> results; // Functions of the class that could return it.
  };

  struct Diagnostic
  {
    std::string file;
    unsigned line;
    unsigned column;
    bool error;
    std::string rule;
    std::string text;
    std::vector<Note> notes;
    std::string function = ""; // That was being checked, if any.
    std::optional<Offer> offer = std::nullopt;
  };

  struct TrustedEntry
  {
    std::string where;
    std::string what;
    std::string reason;
  };

  // Something in a file, for a list of them.
  struct Spot
  {
    unsigned line;
    unsigned column;
    std::string text;

    auto operator<=>(const Spot &) const = default;
  };

  // A file outside the system headers, and what holds for it as a whole.
  struct Source
  {
    Profile profile = Profile::Legacy;
    bool stated = false;                            // By the file itself, with AU_PROFILE.
    std::map<std::string, std::set<Spot>> breaches; // Rules of the contract it does not follow, and where.
    std::set<Spot> unmarked;                        // Borrows without a lifetime, in a file that is not checked.
    std::set<std::string> includes;                 // Files outside the system headers, and those of modules.
  };

  // One declaration of something that has the same name in every file of a program.
  struct Symbol
  {
    enum Kind
    {
      Function,
      Global,
      Class,
    };

    Kind kind = Function;
    std::string name;
    std::string file;
    unsigned line = 0;
    Profile profile = Profile::Legacy;
    bool trusted = false;
    bool defined = false;
    bool shared = false;   // May be defined in many files, if all are the same.
    bool constant = false; // Has its value before the program starts.
    bool inside = false;   // Has trusted code in it.
    std::string type;      // For people: the same type can be printed in more than one way.
    std::string type_id;   // For comparing.
    std::string lifetimes;
    unsigned hash = 0; // Of the code, if it is shared.

    auto operator<=>(const Symbol &) const = default;
  };

  // What a function calls and reads, for finding out what happens when globals are destroyed.
  struct ExitNode
  {
    using Place = std::pair<std::string, unsigned>;

    struct Read
    {
      std::string name;
      std::set<Place> places;
    };

    std::set<std::string> next;        // Names of other nodes.
    std::map<std::string, Read> reads; // Of globals that are destroyed at the end.
    std::set<Place> unknown;           // Calls of something that is only known at run time.
  };

  // A global that is destroyed at the end.
  struct ExitGlobal
  {
    std::string name;
    std::string file;
    unsigned line = 0;
    unsigned order = 0;   // In its file.
    bool ordered = false; // Whether that says when it is destroyed.
    bool thread = false;  // Each thread has its own.
    std::set<std::string> next;
  };

  struct Exits
  {
    std::map<std::string, ExitNode> nodes;
    std::map<std::string, ExitGlobal> globals;
  };

  // One compiled file. The same source can be compiled more than once, in different ways.
  struct Object
  {
    unsigned id = 0;
    std::string source;
    bool strict = false;
    std::set<std::string> checks; // On arithmetic.
    bool exceptions = false;      // Whether it is built with them.
    std::string unwinds;          // A Strict or trusted function that an exception could get through without them.
  };

  // A change to the text of a file: how much to take away, and what to put there.
  struct Edit
  {
    unsigned length = 0;
    std::string text;
  };

  // A function with AU_ENSURES, and what has to change so that it is checked while the program runs.
  struct Promised
  {
    unsigned line = 0;
    std::string problem; // Why that is not possible, if it is not.
    std::map<unsigned, Edit> edits;
  };

  struct PromisedFile
  {
    std::string real; // The path without symbolic links.
    std::map<unsigned, Promised> functions;
    std::map<unsigned, Promised> members; // Those that have to keep an AU_INVARIANT.
    std::map<unsigned, Edit> calls;       // That can fail. Only for --failures.
  };

  // A function with conditions that was called with generated inputs.
  struct Tried
  {
    std::string name;
    std::string problem; // Why that was not possible, if it was not.
    unsigned calls = 0;
    unsigned examples = 0;
  };

  // Everything one run finds, over all translation units.
  struct Results
  {
    std::vector<Diagnostic> diagnostics;
    std::vector<TrustedEntry> trusted;
    std::map<std::string, Source> sources;
    std::set<std::string> checked;                        // Strict functions checked.
    std::map<std::string, std::set<std::string>> refused; // Those with an error, and what the errors say.
    std::set<std::string> believed;                       // Files of --believe that were used.
    std::set<std::string> proven;                         // Functions marked AU_PROVEN.
    // Library functions outside the model that were used anyway. True for those that needed the worst assumed.
    std::map<std::string, bool> library;
    std::string object;                    // The one being read.
    std::map<std::string, Object> objects; // By the name of the object file.
    // Every declaration, by the name that the linker uses, and the objects that contain it.
    std::map<std::string, std::map<Symbol, std::set<unsigned>>> symbols;
    // What Strict code uses without having seen its definition: the file and place, and the objects.
    std::map<std::string, std::map<std::pair<std::string, Spot>, std::set<unsigned>>> elsewhere;

    // Functions that were taken to have no trusted code, because their class went to another thread: the place, the
    // class, and the objects.
    std::map<std::string, std::map<std::pair<std::string, Spot>, std::set<unsigned>>> untrusted;

    std::map<unsigned, Exits> exits; // By object.

    std::map<std::string, PromisedFile> promised; // By the path of the file. Only for --sanitize.

    std::map<std::string, Tried> tried; // By place, name and type.
    std::set<std::string> tried_errors; // The places of what was found that way.

    std::set<std::string> seen; // Diagnostics already reported, because headers are parsed many times.

    // Where the templates are that some file uses: the file, line and column.
    std::set<std::tuple<std::string, unsigned, unsigned>> used_templates;

    // Main file to generated Lean, and to the names that need a proof.
    std::map<std::string, std::string> lean;
    std::map<std::string, std::vector<std::string>> lean_names;

    auto errors() const -> unsigned;
    auto forget_used_templates() -> void;
  };

  // What to do with code that does not follow the contract, or that was not checked at all.
  enum class Compliance
  {
    Off, // Only say what was not checked.
    Warn,
    Error,
  };

  // Whose code something is, apart from system headers.
  enum class Origin
  {
    Project,
    Excluded,
    Believed,
  };

  struct Options
  {
    Compliance compliance = Compliance::Warn;
    Profile default_profile = Profile::Legacy;
    bool emit_lean = false;
    bool find_promises = false;
    bool find_failures = false;
    unsigned inputs = 0;              // How many to generate for each function with conditions.
    bool goals = true;                // Whether to warn about functions without any.
    std::vector<std::string> exclude; // Other libraries, treated like system headers.
    std::vector<std::string> believe; // Libraries that are checked in a project of their own.
  };

  // One translation unit.
  class Unit
  {
public:
    Unit(clang::ASTContext &ctx, clang::Sema &sema, const clang::CodeGenOptions &codegen, Results &results,
         const Options &options);

    clang::ASTContext &ctx;
    clang::Sema &sema;
    const clang::CodeGenOptions &codegen;
    Results &results;
    const Options &options;
    std::string function;        // The one being checked.
    std::set<std::string> found; // What the errors in the function being checked say, even if reported before.

    auto error(clang::SourceLocation loc, std::string rule, std::string text, std::vector<Note> notes = {},
               std::optional<Offer> offer = std::nullopt) -> void;
    auto warning(clang::SourceLocation loc, std::string rule, std::string text) -> void;
    // What to do about a declaration that Strict cannot rely on because of its file. Said once per file.
    auto why_not_relied_on(const clang::Decl *d) -> std::vector<Note>;
    // Notes that the program relies on `f` to stop it when it is called wrongly. Reported once per file.
    auto need_hardening(const clang::FunctionDecl *f, clang::SourceLocation loc) -> void;
    std::set<const clang::CXXRecordDecl *> foreign_types; // Classes of other libraries that Strict code here holds.
    clang::SourceLocation unhardened;                     // The first call to one that does not.

    // The same for arithmetic that C++ leaves undefined: in `e` itself, or in what a library function does.
    auto need_arithmetic(const clang::Expr *e) -> void;
    // The same for an index that only the compiler can check, because it is not a constant.
    auto need_array_bounds(clang::SourceLocation loc) -> void;
    auto need_library_arithmetic(const clang::FunctionDecl *f, clang::SourceLocation loc) -> void;
    // The same for loops: C++ lets the compiler assume that they end.
    auto need_endless_loops(const clang::FunctionDecl *f) -> void;
    clang::SourceLocation endless_at; // The first place that needs it.
    auto need_stack_probes(const clang::FunctionDecl *f) -> void;
    clang::SourceLocation unprobed_at;
    auto frame_limit() const -> unsigned;
    auto limits_frames(clang::SourceLocation loc) const -> bool;
    auto report_arithmetic() -> void;
    auto arithmetic_checks(clang::SourceLocation loc) const -> std::set<std::string>;

    // Checks that a global that Strict code reads has its value, or notes that another file has to say so.
    auto use_global(const clang::VarDecl *v, clang::SourceLocation loc) -> void;
    auto use_elsewhere(const std::string &name, clang::SourceLocation loc) -> void;
    // Notes that `r` can only go to another thread if `f`, which is defined in another file, has no trusted code.
    auto use_untrusted(const clang::CXXRecordDecl *r, const clang::FunctionDecl *f, clang::SourceLocation loc) -> void;

    auto source(clang::SourceLocation loc) -> Source &;
    auto spot(clang::SourceLocation loc, std::string text) -> Spot;
    auto breach(clang::SourceLocation loc, const std::string &rule, std::string text) -> void;

    auto again(const Diagnostic &d) -> void; // Something found before, unless it is still reported.
    auto note(clang::SourceLocation loc, std::string text) -> Note;
    auto position(clang::SourceLocation loc) -> std::string;

    auto profile_of(clang::SourceLocation loc) -> Profile;

    auto origin_of(clang::SourceLocation loc) -> Origin;

    // Whether this is Strict code of the project itself. What is believed is Strict too, but not checked here.
    auto is_checked(clang::SourceLocation loc) -> bool
    {
      return profile_of(loc) == Profile::Strict && origin_of(loc) == Origin::Project;
    }

    auto profile_of(const clang::Decl *d) -> Profile
    {
      return profile_of(d->getLocation());
    }

private:
    std::map<clang::FileID, Profile> m_profiles;
    std::map<clang::FileID, Origin> m_origins;
    std::set<clang::FileID> m_explained; // Files that why_not_relied_on has spoken about.
    std::set<std::string> undefined;     // The checks that are missing,
    clang::SourceLocation undefined_at;  // and the first place that needs one.

    auto need(unsigned needs, clang::SourceLocation loc) -> void;

    auto report(bool is_error, clang::SourceLocation loc, std::string rule, std::string text, std::vector<Note> notes,
                std::optional<Offer> offer = std::nullopt) -> void;
    auto read_profiles(const clang::DeclContext *dc) -> void;
  };

  // The declaration as its author wrote it. Clang drops type annotations when it instantiates templates,
  // so lifetimes are always read from here.
  auto pattern_of(const clang::FunctionDecl *f) -> const clang::FunctionDecl *;
  auto pattern_of(const clang::CXXRecordDecl *r) -> const clang::CXXRecordDecl *;
  auto pattern_of(const clang::FieldDecl *f) -> const clang::FieldDecl *;

  // The text of the `// SAFETY:` comment right above the line that `loc` was written on. Empty if there is none.
  auto safety_comment(const clang::SourceManager &sm, clang::SourceLocation loc) -> std::string;

  // The reason given for trusted code, if `attrs` marks any: AU_TRUSTED("reason"), or Auxid's AU_UNSAFE with a
  // SAFETY comment above it.
  template<typename Attrs>
  auto reason_in(const Attrs &attrs, const clang::SourceManager &sm) -> std::optional<std::string>
  {
    for (const clang::Attr *a : attrs)
    {
      const auto *s = llvm::dyn_cast<clang::SuppressAttr>(a);
      if (!s || s->diagnosticIdentifiers_size() == 0)
        continue;
      if (*s->diagnosticIdentifiers_begin() == "au::unsafe")
        return safety_comment(sm, s->getLocation());
      if (*s->diagnosticIdentifiers_begin() != "au::trusted")
        continue;
      return s->diagnosticIdentifiers_size() > 1 ? (s->diagnosticIdentifiers_begin() + 1)->str() : std::string();
    }
    return std::nullopt;
  }

  // Whether `d` belongs to a file of the project that this unit compiles: not to a system header, not to a module,
  // which is checked where it is compiled, and not to the validator's own header.
  auto is_ours(Unit &unit, const clang::Decl *d) -> bool;

  auto trusted_reason(const clang::Decl *d) -> std::optional<std::string>;

  enum class Spec
  {
    None,
    Requires,
    Assert, // Anywhere in a function, unlike the others.
    Ensures,
    Example,
    Proven,
  };

  // Which specification statement this is, if it is one.
  auto spec_kind(const clang::Stmt *s) -> Spec;

  // The condition of an AU_REQUIRES or AU_ENSURES. `result` receives the variable that names the result.
  auto spec_condition(Unit &unit, const clang::FunctionDecl *f, const clang::Stmt *s, const clang::VarDecl *&result)
      -> const clang::Expr *;

  auto is_proven(const clang::FunctionDecl *f) -> bool;

  // Whether AU_REQUIRES and the like call this function, which does nothing. It takes the condition, whose variables
  // may have types that Strict does not accept, as in a trusted function.
  auto is_macro_helper(const clang::FunctionDecl *f) -> bool;

  // Whether AU_INVARIANT made this function.
  auto is_invariant(const clang::FunctionDecl *f) -> bool;
  auto invariants_of(const clang::CXXRecordDecl *r) -> std::vector<const clang::CXXMethodDecl *>;

  // Whether the object must be right when `m` returns.
  auto keeps_invariant(const clang::CXXMethodDecl *m) -> bool;

  // Which translation unit is being read. What is remembered about declarations is only valid for one of them, and the
  // address of its ASTContext does not tell, because the next one can get the same address.
  auto unit_number() -> unsigned;

  // True for code of another library: a system header, or a file of --exclude. Clang also treats those as system
  // headers, but forgets it when they come through a module.
  auto is_foreign(const clang::Decl *d) -> bool;

  // The lifetimes that a declaration states or implies, for comparing it with another one.
  auto lifetimes_text(const clang::FunctionDecl *f) -> std::string;
  auto lifetimes_text(const clang::VarDecl *v) -> std::string;
  auto lifetimes_text(const clang::CXXRecordDecl *r) -> std::string;

  // ---- Callers

  // Whether parameter `i` is marked AU_CALLED_LATER.
  auto is_called_later(const clang::FunctionDecl *f, unsigned i) -> bool;

  // What the caller of an AU_NEEDS_TRUSTED function promises.
  auto caller_promise(const clang::FunctionDecl *f) -> std::optional<std::string>;
  // Reports a use of `f` in Strict code, if only trusted code may use it, or a constructor that it passes things to.
  auto check_caller(Unit &unit, const clang::FunctionDecl *f, llvm::ArrayRef<const clang::Expr *> args,
                    clang::SourceLocation loc) -> bool;
  // Which parameters are AU_NULL_TERMINATED, and "result" if what the function returns is.
  auto terminated_text(const clang::FunctionDecl *f) -> std::string;
  auto returns_terminated(const clang::FunctionDecl *f) -> bool;
  // Whether a char pointer surely points at text that ends in a null character.
  auto is_terminated(const clang::Expr *e) -> bool;
  auto check_promise(Unit &unit, const clang::FunctionDecl *f) -> void;
  // Warns if `f` is trusted code that needs more from a pointer than Strict code has to give, and does not say so.
  auto check_marks(Unit &unit, const clang::FunctionDecl *f) -> void;
  // Reports an override that asks more of its caller, or promises less, than the function it overrides.
  auto check_override(Unit &unit, const clang::CXXMethodDecl *f) -> void;

  // ---- Threads

  // The name of a standard library class, or nothing. Classes in a namespace of their own have it in front.
  auto std_class_name(const clang::CXXRecordDecl *r) -> std::string;
  auto type_arguments(const clang::CXXRecordDecl *r) -> std::vector<clang::QualType>;
  // A library class that Strict code can use, because its type shows everything it holds.
  auto is_known_library(const clang::CXXRecordDecl *r) -> bool;
  // A class of another library that is nothing but numbers.
  auto is_only_numbers(const clang::CXXRecordDecl *r) -> bool;

  // What a function needs of its parameters, and of its object (-1): true for AU_NEEDS_SYNC, false for AU_NEEDS_SEND.
  struct Needs
  {
    std::set<std::pair<int, bool>> marks;

    auto text() const -> std::string;
  };

  auto needs_of(const clang::FunctionDecl *f) -> Needs;
  // Which parameter of `written` became parameter `i` of `actual`, which can have more or fewer because of a pack.
  auto written_index(const clang::FunctionDecl *written, const clang::FunctionDecl *actual, unsigned i)
      -> std::optional<unsigned>;
  auto has_trusted_code(Unit &unit, const clang::FunctionDecl *f) -> bool;
  // Checks what a call hands to other threads.
  auto check_threads(Unit &unit, const clang::FunctionDecl *f, llvm::ArrayRef<const clang::Expr *> args,
                     clang::SourceLocation loc) -> void;
  // A global that threads share without anything that starts one: its type must allow that.
  auto check_shared_global(Unit &unit, const clang::VarDecl *v) -> void;
  auto check_thread_marks(Unit &unit, const clang::CXXRecordDecl *r) -> void;
  auto thread_marks_text(const clang::CXXRecordDecl *r) -> std::string;

  // Whether the text of a comparison shows that it puts things in an order, as std::sort needs.
  auto is_order(const clang::FunctionDecl *f) -> bool;
  // Whether a class says AU_SORTABLE, and nobody else has written a comparison for it.
  auto is_sortable(const clang::CXXRecordDecl *r) -> bool;
  // The reason of an AU_SORTABLE on the class itself.
  auto sortable_reason(const clang::CXXRecordDecl *r) -> std::optional<std::string>;

  // Whether a cast to an enum without a fixed type gives a value that the enum can hold.
  auto in_enum_range(const clang::CastExpr *e, const clang::ASTContext &ctx) -> bool;

  // What the syntax tree does not show.
  struct Written
  {
    std::vector<clang::SourceLocation> pragmas;
    std::vector<std::pair<clang::SourceLocation, std::string>> unknown; // Attributes that Clang ignores.
    std::map<clang::SourceLocation, std::string> narrowed; // Conversions that Clang says may change a number.
  };

  auto check_written(Unit &unit, const Written &written) -> void;
  // Whether the compiler, which does not define __auxid_validator__, sees the same code.
  auto check_shipped(Unit &unit, clang::CompilerInstance &ci) -> void;
  auto check_unit(Unit &unit) -> void;
  // How much stack a thread has, for the next one. Everything is sized for the usual 8 MB if nobody says so.
  inline constexpr uint64_t USUAL_STACK = 8 * 1024 * 1024;
  inline uint64_t g_stack_size = USUAL_STACK;
  // Reads a size such as "24K", "8M" or "24576". Empty if it is not one.
  auto read_size(llvm::StringRef text) -> std::optional<uint64_t>;
  // Warns about functions that call themselves without a limit.
  auto check_depth(Unit &unit, llvm::ArrayRef<const clang::FunctionDecl *> functions) -> void;
  // Warns about a parse_int() whose result is only checked for being below 0, because "-0" gets through.
  auto check_digits(Unit &unit, llvm::ArrayRef<const clang::FunctionDecl *> functions) -> void;
  // Warns about a block of a shared list that nested calls put something into.
  auto check_ranges(Unit &unit, llvm::ArrayRef<const clang::FunctionDecl *> functions) -> void;
  // Warns about a list whose nodes free each other, one inside the other.
  auto check_chains(Unit &unit, llvm::ArrayRef<const clang::CXXRecordDecl *> classes) -> void;
  // Warns about a flag that is set, and that nobody looks at in a case where the function is sure to leave earlier.
  auto check_flags(Unit &unit, llvm::ArrayRef<const clang::FunctionDecl *> functions) -> void;
  // Reports a copy that is changed, and that nobody reads.
  auto check_exceptions(Unit &unit) -> void;
  auto check_copies(Unit &unit, llvm::ArrayRef<const clang::FunctionDecl *> functions) -> void;
  // Runs those of Clang's own checks that look for wrong logic, on every file of the project.
  auto check_logic(Unit &unit) -> void;
  auto emit_unit(Unit &unit) -> void;
  auto check_compliance(Unit &unit) -> void;
  // Calls the functions that have AU_REQUIRES or AU_ENSURES with generated inputs, without running them.
  auto try_inputs(Unit &unit) -> void;
  auto tried_summary(const Results &results) -> std::string;
  // Values for the parameters of `f` that every AU_REQUIRES in `specs` accepts, if some were found.
  auto find_accepted(Unit &unit, const clang::FunctionDecl *f, const std::vector<const clang::Stmt *> &specs)
      -> std::optional<std::vector<clang::APValue>>;

  // Finds what AU_ENSURES and AU_INVARIANT are about, for --sanitize.
  auto find_promises(Unit &unit) -> void;

  // Finds the calls that can fail, for --failures.
  auto find_failures(Unit &unit) -> void;

  // Where to put changes to a file. Nothing if it is not a real file.
  auto promised_file(Unit &unit, clang::FileID id) -> PromisedFile *;
  // Finds the borrows that lack a lifetime in files that are not borrow checked.
  auto find_unmarked(Unit &unit) -> void;

  // How the build compiles one file.
  struct BuildCommand
  {
    std::string file; // From shorten().
    std::vector<std::string> args;
  };

  // Whether the files of --believe are built with the same checks as `checked`, the files that were given.
  auto check_believed(Results &results, const Options &options, const std::vector<BuildCommand> &commands,
                      const std::set<std::string> &checked) -> void;
  // Turns what holds for whole files into reports, once every unit has been read.
  auto summarize(Results &results, const Options &options) -> void;
} // namespace av
