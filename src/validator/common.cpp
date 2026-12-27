// auxid-validator: profiles, diagnostics and reading the macros back.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

#include "common.hpp"
#include "system.hpp"

#include <clang/Lex/MacroInfo.h>
#include <clang/Lex/Preprocessor.h>
#include <clang/Sema/Template.h>

using namespace clang;

namespace av
{
  auto profile_name(Profile p) -> const char *
  {
    switch (p)
    {
    case Profile::Legacy:
      return "legacy";
    case Profile::Standard:
      return "standard";
    case Profile::Strict:
      return "strict";
    case Profile::Trusted:
      return "trusted";
    case Profile::System:
      return "system";
    }
    return "?";
  }

  auto Results::errors() const -> unsigned
  {
    unsigned n = 0;
    for (const auto &d : diagnostics)
      n += d.error;
    return n;
  }

  // One file may use a template that another one only sees.
  auto Results::forget_used_templates() -> void
  {
    llvm::erase_if(diagnostics, [&](const Diagnostic &d) {
      return d.rule == "not-instantiated" && used_templates.count({d.file, d.line, d.column}) != 0;
    });
  }

  static unsigned units = 0;

  auto unit_number() -> unsigned
  {
    return units;
  }

  static Unit *current = nullptr; // The one that unit_number() counts.

  auto is_foreign(const Decl *d) -> bool
  {
    return d->getASTContext().getSourceManager().isInSystemHeader(d->getLocation()) ||
           (current && &current->ctx == &d->getASTContext() &&
            current->origin_of(d->getLocation()) == Origin::Excluded);
  }

  Unit::Unit(ASTContext &ctx, Sema &sema, const CodeGenOptions &codegen, Results &results, const Options &options)
      : ctx(ctx), sema(sema), codegen(codegen), results(results), options(options)
  {
    ++units;
    current = this;
    read_profiles(ctx.getTranslationUnitDecl());
  }

  auto Unit::read_profiles(const DeclContext *dc) -> void
  {
    const auto &sm = ctx.getSourceManager();
    for (const Decl *d : dc->decls())
    {
      if (const auto *ns = dyn_cast<NamespaceDecl>(d))
        read_profiles(ns);
      const auto *r = dyn_cast<RecordDecl>(d);
      if (!r)
        continue;
      for (const auto *a : r->specific_attrs<AnnotateAttr>())
      {
        StringRef text = a->getAnnotation();
        // Two files with an AU_PROFILE in the same line declare the same struct, and the second also has the mark of
        // the first.
        if (a->isInherited() || !text.consume_front("au::profile:"))
          continue;

        Profile p = Profile::Legacy;
        if (text == "strict")
          p = Profile::Strict;
        else if (text == "standard")
          p = Profile::Standard;
        else if (text == "trusted")
          p = Profile::Trusted;
        else if (text != "legacy")
          error(r->getLocation(), "profile", "unknown profile '" + text.str() + "'");

        if (p == Profile::Trusted)
        {
          std::string reason;
          if (a->args_size() == 1)
            if (const auto *s = dyn_cast<StringLiteral>((*a->args_begin())->IgnoreParenImpCasts()))
              reason = s->getString().str();
          if (reason.empty())
            error(r->getLocation(), "trusted-reason", "a trusted file must say why: AU_PROFILE(trusted, \"reason\")");
          results.trusted.push_back({position(r->getLocation()), "file", reason});
        }

        const FileID file = sm.getFileID(sm.getExpansionLoc(r->getLocation()));
        const auto [it, added] = m_profiles.emplace(file, p);
        if (!added && it->second != p)
          error(r->getLocation(), "profile", "this file already has a different profile");
      }
    }
  }

  auto Unit::origin_of(SourceLocation loc) -> Origin
  {
    if (options.exclude.empty() && options.believe.empty())
      return Origin::Project;
    const auto &sm = ctx.getSourceManager();
    const FileID id = sm.getFileID(sm.getExpansionLoc(loc));
    const auto [it, added] = m_origins.emplace(id, Origin::Project);
    if (!added)
      return it->second;
    const auto file = sm.getFileEntryRefForID(id);
    if (!file)
      return it->second;
    const std::string name = shorten(file->getName().str());
    if (is_in(name, options.exclude))
      it->second = Origin::Excluded;
    else if (is_in(name, options.believe))
    {
      it->second = Origin::Believed;
      results.believed.insert(name);
    }
    return it->second;
  }

  auto Unit::profile_of(SourceLocation loc) -> Profile
  {
    const auto &sm = ctx.getSourceManager();
    loc = sm.getExpansionLoc(loc);
    if (loc.isInvalid() || sm.isInSystemHeader(loc))
      return Profile::System;
    const Origin origin = origin_of(loc);
    if (origin == Origin::Excluded)
      return Profile::System;
    const auto it = m_profiles.find(sm.getFileID(loc));
    if (it != m_profiles.end())
      return it->second;
    return origin == Origin::Believed ? Profile::Strict : options.default_profile;
  }

  auto Unit::why_not_relied_on(const Decl *d) -> std::vector<Note>
  {
    const auto &sm = ctx.getSourceManager();
    const SourceLocation loc = sm.getExpansionLoc(d->getLocation());
    const FileID id = sm.getFileID(loc);
    if (loc.isInvalid() || m_explained.count(id) != 0 || origin_of(loc) == Origin::Excluded)
      return {};
    std::string text;
    if (sm.isInSystemHeader(loc))
      text = "this file was found in a folder of system headers. If it belongs to your project, give the compiler that "
             "folder with -I and not with -isystem (in CMake: without SYSTEM)";
    else if (origin_of(loc) == Origin::Project && m_profiles.count(id) == 0)
      text = "this file has no AU_PROFILE. If it is ready for Strict, AU_PROFILE(strict) in it is enough";
    else
      return {};
    m_explained.insert(id);
    return {note(loc, std::move(text))};
  }

  auto Unit::source(SourceLocation loc) -> Source &
  {
    const auto &sm = ctx.getSourceManager();
    loc = sm.getExpansionLoc(loc);
    Source &s = results.sources[sm.getPresumedLoc(loc).getFilename()];
    s.profile = profile_of(loc);
    s.stated = m_profiles.count(sm.getFileID(loc)) != 0;
    return s;
  }

  auto Unit::spot(SourceLocation loc, std::string text) -> Spot
  {
    const auto &sm = ctx.getSourceManager();
    const PresumedLoc p = sm.getPresumedLoc(sm.getExpansionLoc(loc));
    return {p.getLine(), p.getColumn(), std::move(text)};
  }

  auto Unit::breach(SourceLocation loc, const std::string &rule, std::string text) -> void
  {
    source(loc).breaches[rule].insert(spot(loc, std::move(text)));
  }

  auto Unit::position(SourceLocation loc) -> std::string
  {
    const auto &sm = ctx.getSourceManager();
    const PresumedLoc p = sm.getPresumedLoc(sm.getExpansionLoc(loc));
    return p.isValid() ? std::string(p.getFilename()) + ":" + std::to_string(p.getLine()) : "<unknown>";
  }

  auto Unit::note(SourceLocation loc, std::string text) -> Note
  {
    const auto &sm = ctx.getSourceManager();
    const PresumedLoc p = sm.getPresumedLoc(sm.getExpansionLoc(loc));
    return {p.isValid() ? p.getFilename() : "", p.isValid() ? p.getLine() : 0, std::move(text)};
  }

  auto Unit::report(bool is_error, SourceLocation loc, std::string rule, std::string text, std::vector<Note> notes,
                    std::optional<Offer> offer) -> void
  {
    const auto &sm = ctx.getSourceManager();
    const PresumedLoc p = sm.getPresumedLoc(sm.getExpansionLoc(loc));
    Diagnostic d{p.isValid() ? p.getFilename() : "",
                 p.isValid() ? p.getLine() : 0,
                 p.isValid() ? p.getColumn() : 0,
                 is_error,
                 std::move(rule),
                 std::move(text),
                 std::move(notes),
                 function,
                 std::move(offer)};
    if (results.seen.insert(d.file + ":" + std::to_string(d.line) + ":" + std::to_string(d.column) + d.rule + d.text)
            .second)
      results.diagnostics.push_back(std::move(d));
  }

  auto Unit::error(SourceLocation loc, std::string rule, std::string text, std::vector<Note> notes,
                   std::optional<Offer> offer) -> void
  {
    found.insert(rule + ": " + text);
    report(true, loc, std::move(rule), std::move(text), std::move(notes), std::move(offer));
  }

  // libc++ writes how it was configured into the ABI tag of its functions, such as "fqe230107". The first letter is
  // the hardening mode, and the next is what a failed check does. Reading it from the function itself also gives
  // the right answer for one that came from a module compiled with other flags.
  static auto is_hardened(const FunctionDecl *f, Preprocessor &pp) -> bool
  {
    const auto *tag = f->getAttr<AbiTagAttr>();
    if (!tag) // Written outside its class. Only the declaration inside has the tag then.
      for (const FunctionDecl *d : pattern_of(f)->redecls())
        if (tag = d->getAttr<AbiTagAttr>(); tag)
          break;
    if (tag)
      for (const StringRef t : tag->tags())
      {
        const StringRef letters = t.take_while([](char c) { return llvm::isAlpha(c); });
        if ((letters.size() != 2 && letters.size() != 3) || t.size() == letters.size() ||
            !StringRef("nfsd").contains(t[0]))
          continue;
        // Older versions have no second letter for this: a failed check always stops the program.
        return t[0] != 'n' && (letters.size() == 2 || letters[1] == 'q' || letters[1] == 'e');
      }
    // The other libraries have macros. Defining one after their headers were read would change nothing, so it has to
    // come from the command line or from the library itself.
    const auto macro = [&](StringRef name) -> const MacroInfo * {
      const MacroInfo *m = pp.getMacroInfo(pp.getIdentifierInfo(name));
      const auto &sm = pp.getSourceManager();
      return m && (sm.isWrittenInCommandLineFile(m->getDefinitionLoc()) ||
                   sm.isWrittenInBuiltinFile(m->getDefinitionLoc()) || sm.isInSystemHeader(m->getDefinitionLoc()))
                 ? m
                 : nullptr;
    };
    if (macro("_GLIBCXX_ASSERTIONS"))
      return true;
    // Microsoft's library has one macro for each class. It is 0 or 1, or the name of the macro for all classes.
    const auto *method = dyn_cast<CXXMethodDecl>(f);
    std::string name = method ? method->getParent()->getName().upper() : "";
    if (StringRef(name).starts_with("_OPTIONAL_")) // Its base classes have some of its functions.
      name = "OPTIONAL";
    // These only pass the call on to the container that they are made of.
    if (const auto *spec = method ? dyn_cast<ClassTemplateSpecializationDecl>(method->getParent()) : nullptr;
        spec && (name == "QUEUE" || name == "STACK" || name == "PRIORITY_QUEUE") &&
        spec->getTemplateArgs().size() > 1 && spec->getTemplateArgs()[1].getKind() == TemplateArgument::Type)
      if (const CXXRecordDecl *r = spec->getTemplateArgs()[1].getAsType()->getAsCXXRecordDecl();
          r && r->isInStdNamespace())
        name = r->getName().upper();
    const MacroInfo *m = method ? macro("_MSVC_STL_HARDENING_" + name) : nullptr;
    // A file that only imports modules has none of the library's macros. Then the command line has to say it.
    const bool imported = !macro("_MSVC_STL_HARDENING_VECTOR");
    if (method && !m && imported &&
        llvm::is_contained({"ARRAY", "BASIC_STRING", "BASIC_STRING_VIEW", "BITSET", "DEQUE", "EXPECTED", "FORWARD_LIST",
                            "LIST", "MDSPAN", "OPTIONAL", "SPAN", "VALARRAY", "VECTOR"},
                           name))
      m = macro("_MSVC_STL_HARDENING");
    for (int depth = 0; m && depth < 4; ++depth)
    {
      if (m->getNumTokens() != 1)
        return false;
      const Token &t = m->getReplacementToken(0);
      if (t.isLiteral())
      {
        // What a failed check does can be replaced too, and then nothing says that it stops the program.
        const MacroInfo *stop = pp.getMacroInfo(pp.getIdentifierInfo("_MSVC_STL_DOOM_FUNCTION"));
        return pp.getSpelling(t) == "1" &&
               (stop ? pp.getSourceManager().isInSystemHeader(stop->getDefinitionLoc()) : imported);
      }
      m = t.getIdentifierInfo() ? macro(t.getIdentifierInfo()->getName()) : nullptr;
    }
    return false;
  }

  auto Unit::need_hardening(const FunctionDecl *f, SourceLocation loc) -> void
  {
    if (is_hardened(f, sema.getPreprocessor()))
      return;
    found.insert("unhardened: the standard library is built without its own checks");
    if (unhardened.isInvalid() || ctx.getSourceManager().isBeforeInTranslationUnit(loc, unhardened))
      unhardened = loc;
  }

  auto Unit::again(const Diagnostic &d) -> void
  {
    if (results.seen.insert(d.file + ":" + std::to_string(d.line) + ":" + std::to_string(d.column) + d.rule + d.text)
            .second)
      results.diagnostics.push_back(d);
  }

  auto Unit::warning(SourceLocation loc, std::string rule, std::string text) -> void
  {
    report(false, loc, std::move(rule), std::move(text), {});
  }

  auto pattern_of(const FunctionDecl *f) -> const FunctionDecl *
  {
    f = f->getCanonicalDecl();
    while (true)
    {
      const FunctionDecl *p = f->getTemplateInstantiationPattern(/*ForDefinition=*/false);
      if (!p)
        p = f->getInstantiatedFromMemberFunction();
      if (!p || p->getCanonicalDecl() == f)
        return f;
      f = p->getCanonicalDecl();
    }
  }

  auto pattern_of(const CXXRecordDecl *r) -> const CXXRecordDecl *
  {
    const CXXRecordDecl *p = r->getTemplateInstantiationPattern();
    // A file that only declares a function with this type has no need to instantiate it. Its lifetimes are the same.
    if (const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r); !p && spec && !r->hasDefinition())
      p = spec->getSpecializedTemplate()->getTemplatedDecl();
    if (!p)
      p = r;
    return p->getDefinition() ? p->getDefinition() : p;
  }

  auto pattern_of(const FieldDecl *f) -> const FieldDecl *
  {
    const auto *r = dyn_cast<CXXRecordDecl>(f->getParent());
    if (!r)
      return f;
    const CXXRecordDecl *p = pattern_of(r);
    if (p == r)
      return f;
    for (const FieldDecl *g : p->fields())
      if (g->getFieldIndex() == f->getFieldIndex())
        return g;
    return f;
  }

  auto safety_comment(const SourceManager &sm, SourceLocation loc) -> std::string
  {
    if (loc.isMacroID()) // From the attribute inside AU_UNSAFE to where AU_UNSAFE was written.
      loc = sm.getImmediateMacroCallerLoc(loc);
    const auto [file, offset] = sm.getDecomposedLoc(sm.getSpellingLoc(loc));
    bool invalid = false;
    const StringRef text = sm.getBufferData(file, &invalid);
    if (invalid)
      return {};
    StringRef above = text.take_front(offset);
    above = above.take_front(above.rfind('\n') == StringRef::npos ? 0 : above.rfind('\n'));
    std::string comment;
    while (!above.empty())
    {
      const size_t start = above.rfind('\n') == StringRef::npos ? 0 : above.rfind('\n') + 1;
      StringRef line = above.drop_front(start).trim();
      if (!line.consume_front("//"))
        break;
      comment = comment.empty() ? line.trim().str() : line.trim().str() + " " + comment;
      above = above.take_front(start == 0 ? 0 : start - 1);
    }
    const auto [before, reason] = StringRef(comment).split("SAFETY:");
    return reason.trim().str();
  }

  auto trusted_reason(const Decl *d) -> std::optional<std::string>
  {
    for (const Decl *r : d->redecls())
      if (r->hasAttrs())
        if (auto reason = reason_in(r->getAttrs(), d->getASTContext().getSourceManager()))
          return reason;
    return std::nullopt;
  }

  static auto spec_call(const Stmt *s) -> const CallExpr *
  {
    if (const auto *e = dyn_cast_or_null<Expr>(s))
      return dyn_cast<CallExpr>(e->IgnoreImplicit());
    return nullptr;
  }

  auto is_ours(Unit &unit, const Decl *d) -> bool
  {
    if (isa<TranslationUnitDecl>(d))
      return true;
    if (const auto *ns = dyn_cast<NamespaceDecl>(d); ns && ns->getQualifiedNameAsString() == "au::validator")
      return false;
    return !d->isFromASTFile() && unit.profile_of(d) != Profile::System &&
           unit.origin_of(d->getLocation()) != Origin::Believed;
  }

  auto is_macro_helper(const FunctionDecl *f) -> bool
  {
    const auto *ns = dyn_cast<NamespaceDecl>(f->getDeclContext());
    const auto *body = dyn_cast_or_null<CompoundStmt>(f->getBody());
    return ns && ns->getQualifiedNameAsString() == "au::validator" && body && body->body_empty();
  }

  auto is_invariant(const FunctionDecl *f) -> bool
  {
    const auto marks = f->specific_attrs<AnnotateAttr>();
    return std::any_of(marks.begin(), marks.end(),
                       [](const AnnotateAttr *a) { return a->getAnnotation() == "au::invariant"; });
  }

  auto invariants_of(const CXXRecordDecl *r) -> std::vector<const CXXMethodDecl *>
  {
    std::vector<const CXXMethodDecl *> all;
    for (const CXXMethodDecl *m : r->methods())
      if (is_invariant(m))
        all.push_back(m);
    return all;
  }

  auto keeps_invariant(const CXXMethodDecl *m) -> bool
  {
    return m->getAccess() == AS_public && !m->isStatic() && !m->isConst() && !isa<CXXDestructorDecl>(m) &&
           m->getRefQualifier() != RQ_RValue && !m->getParent()->isLambda();
  }

  auto spec_kind(const Stmt *s) -> Spec
  {
    const CallExpr *call = spec_call(s);
    const FunctionDecl *f = call ? call->getDirectCallee() : nullptr;
    if (!f)
      return Spec::None;
    const std::string name = f->getQualifiedNameAsString();
    if (name == "au::validator::requires_")
      return Spec::Requires;
    if (name == "au::validator::assert_")
      return Spec::Assert;
    if (name == "au::validator::ensures_")
      return Spec::Ensures;
    if (name == "au::validator::example_")
      return Spec::Example;
    if (name == "au::validator::proven_")
      return Spec::Proven;
    return Spec::None;
  }

  static auto returned_expr(const FunctionDecl *f) -> const Expr *
  {
    const auto *body = dyn_cast_or_null<CompoundStmt>(f->getBody());
    if (!body || body->size() != 1)
      return nullptr;
    const auto *ret = dyn_cast<ReturnStmt>(body->body_front());
    return ret ? ret->getRetValue() : nullptr;
  }

  auto spec_condition(Unit &unit, const FunctionDecl *f, const Stmt *s, const VarDecl *&result) -> const Expr *
  {
    result = nullptr;
    const auto *lambda = dyn_cast<LambdaExpr>(spec_call(s)->getArg(0)->IgnoreImplicit());
    if (!lambda)
      return nullptr;
    if (spec_kind(s) == Spec::Requires || spec_kind(s) == Spec::Assert || spec_kind(s) == Spec::Example)
      return returned_expr(lambda->getCallOperator());

    // AU_ENSURES takes the result as `const auto &`. Now that the function's return type is known,
    // have Clang instantiate the condition with it, which also type-checks it.
    FunctionTemplateDecl *tmpl = lambda->getCallOperator()->getDescribedFunctionTemplate();
    if (!tmpl || f->getReturnType()->isVoidType())
    {
      unit.error(s->getBeginLoc(), "spec", "AU_ENSURES needs a function that returns a value");
      return nullptr;
    }
    const QualType type = f->getReturnType().getNonReferenceType().getUnqualifiedType();
    const TemplateArgument args[] = {TemplateArgument(type)};
    const auto *list = TemplateArgumentList::CreateCopy(unit.ctx, args);
    FunctionDecl *inst = unit.sema.InstantiateFunctionDeclaration(tmpl, list, s->getBeginLoc());
    if (!inst)
      return nullptr;
    unit.sema.InstantiateFunctionDefinition(s->getBeginLoc(), inst, /*Recursive=*/true, /*DefinitionRequired=*/true);
    result = inst->getParamDecl(0);
    return returned_expr(inst);
  }

  auto is_proven(const FunctionDecl *f) -> bool
  {
    const auto *body = dyn_cast_or_null<CompoundStmt>(f->getBody());
    if (!body)
      return false;
    for (const Stmt *s : body->body())
      if (spec_kind(s) == Spec::Proven)
        return true;
    return false;
  }
} // namespace av
