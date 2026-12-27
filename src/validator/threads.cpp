// auxid-validator: which types may go to another thread, and which may be used by several at once.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// The rule is Rust's.
//
// - SEND: a value may be handed to another thread.
// - SYNC: several threads may read one value at the same time, through const references.
//
// A type has either if all of its parts do. That is enough for Strict code, because it cannot change anything
// through a const reference: mutable fields are banned, and const reaches through a unique_ptr. Trusted code can
// break that, for example by counting owners behind a const reference. So a class with trusted code inside has
// neither, unless it says so with AU_SEND or AU_SYNC and a reason.
//
// Strict code cannot start a thread itself. Trusted functions that do say what they need: AU_NEEDS_SEND and
// AU_NEEDS_SYNC. The arguments of every call are checked against that, with the types of that call.

#include "common.hpp"
#include "tables.hpp"

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/AST/ASTConcept.h>
#include <clang/AST/Mangle.h>

using namespace clang;

namespace av
{
  namespace
  {
    struct Mark
    {
      std::string reason;
      std::string args; // What the type arguments need: "send", "sync", "any", or both if empty.
      SourceLocation loc;
    };

    // An AU_SEND or AU_SYNC on the class itself.
    auto mark_of(const CXXRecordDecl *r, bool sync) -> std::optional<Mark>
    {
      const CXXRecordDecl *p = pattern_of(r);
      if (!p->hasAttrs())
        return std::nullopt;
      for (const auto *a : p->specific_attrs<AnnotateAttr>())
      {
        if (a->getAnnotation() != (sync ? "au::sync" : "au::send"))
          continue;
        const auto text = [&](unsigned i) -> std::string {
          if (i >= a->args_size())
            return {};
          const Expr *e = a->args_begin()[i];
          if (const auto *c = dyn_cast<ConstantExpr>(e))
            e = c->getSubExpr();
          const auto *s = dyn_cast<StringLiteral>(e->IgnoreParenImpCasts());
          return s ? s->getString().str() : std::string();
        };
        return Mark{text(0), text(1), a->getLocation()};
      }
      return std::nullopt;
    }

    // Looks for trusted blocks and variables in a function.
    struct TrustedInside : RecursiveASTVisitor<TrustedInside>
    {
      const SourceManager *sm = nullptr;
      bool found = false;

      auto VisitAttributedStmt(AttributedStmt *s) -> bool
      {
        found |= reason_in(s->getAttrs(), *sm).has_value();
        return !found;
      }

      auto VisitVarDecl(VarDecl *v) -> bool
      {
        found |= v->hasAttrs() && reason_in(v->getAttrs(), *sm);
        return !found;
      }
    };

    // Whether a base class says AU_SEND or AU_SYNC, and only trusted code can derive from it, because its constructors
    // are AU_NEEDS_TRUSTED. Then who wrote the class has promised it, for example that a lock of a kernel works.
    auto is_promised(const CXXRecordDecl *r, bool sync) -> bool
    {
      if (!r->hasDefinition() || !r->isEffectivelyFinal())
        return false;
      bool promised = false;
      r->forallBases([&](const CXXRecordDecl *b) {
        const auto m = mark_of(b, sync);
        promised |= m && m->args.empty() && !b->ctors().empty() && llvm::all_of(b->ctors(), [](const auto *c) {
                      return c->isDeleted() ||
                             llvm::any_of(c->template specific_attrs<AnnotateAttr>(), [](const AnnotateAttr *x) {
                               return x->getAnnotation() == "au::needs_trusted";
                             });
                    });
        return true;
      });
      return promised;
    }

    // The functions a class has of its own, as written: also the templates, and friends defined inside it.
    auto functions_of(const CXXRecordDecl *r) -> std::vector<const FunctionDecl *>
    {
      std::vector<const FunctionDecl *> out;
      for (const Decl *d : pattern_of(r)->decls())
      {
        if (const auto *f = dyn_cast<FriendDecl>(d))
        {
          d = f->getFriendDecl();
          const FunctionDecl *g = d ? d->getAsFunction() : nullptr;
          if (!g || !g->isThisDeclarationADefinition())
            continue;
        }
        if (d)
          if (const FunctionDecl *f = d->getAsFunction(); f && !f->isImplicit())
            out.push_back(f);
      }
      return out;
    }

    class Threads
    {
  public:
      Threads(Unit &unit, SourceLocation loc) : m_unit(unit), m_loc(loc)
      {
      }

      // Why `t` cannot be sent or shared, as the end of a sentence. Empty if it can.
      auto why_not(QualType t, bool sync) -> std::string
      {
        t = t.getCanonicalType();
        const std::string name = "'" + t.getUnqualifiedType().getAsString(m_unit.ctx.getPrintingPolicy()) + "'";
        if (t->isReferenceType())
          return refers_to(t->getPointeeType(), name, sync);
        t = t.getUnqualifiedType();
        if (t->isPointerType())
        {
          const QualType to = t->getPointeeType();
          if (to->isFunctionType())
            return "";
          if (!to.isConstQualified())
            return name + " is a pointer that allows writing";
          if (to->isVoidType())
            return name + " does not say what it points to";
          return refers_to(to, name, sync);
        }
        if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
          return why_not(a->getElementType(), sync);
        if (const auto *a = dyn_cast<AtomicType>(t.getTypePtr()))
          return why_not(a->getValueType(), false);
        if (t->isBuiltinType() || t->isEnumeralType() || t->isFunctionType() || t->isVectorType() ||
            t->isAnyComplexType())
          return "";
        const CXXRecordDecl *r = t->getAsCXXRecordDecl();
        if (!r)
          return name + " is a type that the validator does not know";
        // A type inside itself has what the rest of it has.
        if (!m_seen.insert({t.getTypePtr(), sync}).second)
          return "";
        if (!r->hasDefinition())
          return name + " is not defined here";
        r = r->getDefinition();
        return m_unit.profile_of(r) == Profile::System ? library(r, name, sync) : own(r, name, sync);
      }

  private:
      Unit &m_unit;
      SourceLocation m_loc;
      std::set<std::pair<const Type *, bool>> m_seen;

      auto refers_to(QualType to, const std::string &name, bool sync) -> std::string
      {
        // The type of a lambda does not say whether it only reads what it captured by reference. So reading and
        // writing both have to be fine to send it, and it is never shared.
        const bool writes = !to.isConstQualified();
        if (sync && writes)
          return name + " allows writing, which several threads could do at once";
        if (const CXXRecordDecl *r = to->getAsCXXRecordDecl(); r && r->hasDefinition())
          if (r = r->getDefinition(); r->isPolymorphic() && !r->isEffectivelyFinal())
            for (const bool each : {true, false})
              if ((each || writes) && !mark_of(r, each))
                return name + " may refer to a derived class, and " + "'" + r->getNameAsString() + "' does not say " +
                       (each ? "AU_SYNC" : "AU_SEND") + ", which would hold for those too";
        if (std::string why = why_not(to, true); !why.empty())
          return why;
        return writes ? why_not(to, false) : "";
      }

      auto arguments(const CXXRecordDecl *r, const std::string &name, bool send, bool sync) -> std::string
      {
        for (const QualType a : type_arguments(r))
          for (const bool each : {false, true})
            if (each ? sync : send)
              if (const std::string why = why_not(a, each); !why.empty())
                return why == name
                           ? why
                           : name + " needs its type argument to be " + (each ? "shared" : "sent") + ", and " + why;
        return "";
      }

      // The standard library's own promise: const functions can be called from many threads.
      auto library(const CXXRecordDecl *r, const std::string &name, bool sync) -> std::string
      {
        const std::string n = std_class_name(r);
        if (n.empty())
        {
          // From C, or another library. Only what is plain data shows all there is to know.
          if (is_only_numbers(r))
            return "";
          if (!r->isCLike() || r->isUnion())
            return name + " is from a library that says nothing about threads";
          return members(r, name, sync);
        }
        // Made for threads. Those that hold something hand it to one thread at a time.
        if (listed(Names::ForThreads, n))
          return "";
        if (n == "atomic")
          return arguments(r, name, true, false);
        if (n == "shared_ptr" || n == "weak_ptr")
        {
          const QualType held = type_arguments(r)[0];
          return held.isConstQualified() ? refers_to(held, name, true)
                                         : name + " lets several owners change what they share";
        }
        if (n == "span")
          return refers_to(type_arguments(r)[0], name, sync);
        if (n == "unique_ptr")
        {
          // It may own an object of a derived class.
          const QualType held = type_arguments(r)[0];
          const QualType object = held->isArrayType() ? m_unit.ctx.getBaseElementType(held) : held;
          if (const CXXRecordDecl *c = object->getAsCXXRecordDecl(); c && c->hasDefinition())
            if (c = c->getDefinition(); c->isPolymorphic() && !c->isEffectivelyFinal() && !mark_of(c, sync))
              return name + " may own a derived class, and '" + c->getNameAsString() + "' does not say " +
                     (sync ? "AU_SYNC" : "AU_SEND") + ", which would hold for those too";
          return arguments(r, name, !sync, sync);
        }
        // These have nothing but what their arguments show, or own what they point to.
        if (is_known_library(r) || listed(Names::SendsElements, n) || r->isEmpty())
          return arguments(r, name, !sync, sync);
        return name + " may hold something that its type does not show";
      }

      auto own(const CXXRecordDecl *r, const std::string &name, bool sync) -> std::string
      {
        const char *mark = sync ? "AU_SYNC" : "AU_SEND";
        if (const auto m = mark_of(r, sync))
        {
          const bool both = m->args.empty();
          return arguments(r, name, both || m->args == "send", both || m->args == "sync");
        }
        if (is_promised(r, sync))
          return "";
        const Profile p = m_unit.profile_of(r);
        if (p != Profile::Strict && p != Profile::Trusted)
          return name + " is in a " + profile_name(p) + " file, and does not say " + mark;
        if (r->isUnion())
          return name + " is a union, and does not say " + mark;
        if (!r->isLambda())
        {
          if (trusted_reason(pattern_of(r)))
            return name + " is trusted, and does not say " + mark;
          for (const FunctionDecl *f : functions_of(r))
          {
            if (f->isDefaulted() || f->isDeleted() || f->isPureVirtual())
              continue;
            const FunctionDecl *def = nullptr;
            f->isDefined(def);
            if (trusted_reason(f) || (def && has_trusted_code(m_unit, def)))
              return name + " has trusted code in '" + f->getNameAsString() + "', and does not say " + mark;
            if (!def)
              m_unit.use_untrusted(r, f, m_loc);
          }
        }
        return members(r, name, sync);
      }

      auto members(const CXXRecordDecl *r, const std::string &name, bool sync) -> std::string
      {
        for (const CXXBaseSpecifier &b : r->bases())
          if (std::string why = why_not(b.getType(), sync); !why.empty())
            return why;
        auto capture = r->isLambda() ? r->captures_begin() : nullptr;
        for (const FieldDecl *f : r->fields())
        {
          QualType t = f->getType();
          std::string what = "the member '" + f->getNameAsString() + "' of " + name;
          if (r->isLambda())
          {
            const LambdaCapture &c = *capture++;
            what = c.capturesThis()       ? "this lambda captures 'this'"
                   : c.capturesVariable() ? "this lambda captures '" + c.getCapturedVar()->getNameAsString() + "'"
                                          : "this lambda captures something";
            if (c.capturesThis() && t->isPointerType())
              t = m_unit.ctx.getLValueReferenceType(t->getPointeeType());
          }
          if (sync && f->isMutable())
            return what + " is mutable, and the class does not say AU_SYNC";
          if (const std::string why = why_not(t, sync); !why.empty())
            return what + (r->isLambda() ? ", and " : " cannot, because ") + why;
        }
        return "";
      }
    };

    // Finds what starts a thread.
    struct Starts : RecursiveASTVisitor<Starts>
    {
      bool found = false;

      auto VisitCXXConstructExpr(CXXConstructExpr *e) -> bool
      {
        const std::string n = std_class_name(e->getConstructor()->getParent());
        found |= (n == "thread" || n == "jthread") && e->getNumArgs() != 0 &&
                 !e->getConstructor()->isCopyOrMoveConstructor();
        return !found;
      }

      auto VisitDeclRefExpr(DeclRefExpr *e) -> bool
      {
        static const std::set<std::string> names = {"pthread_create",  "thrd_create",    "CreateThread",
                                                    "_beginthread",    "_beginthreadex", "dispatch_async",
                                                    "dispatch_async_f"};
        const auto *f = dyn_cast<FunctionDecl>(e->getDecl());
        if (f && f->getDeclName().isIdentifier())
          found |= f->isExternC() ? names.count(f->getNameAsString()) != 0
                                  : f->isInStdNamespace() && f->getName() == "async";
        return !found;
      }
    };
  } // namespace

  auto has_trusted_code(Unit &unit, const FunctionDecl *f) -> bool
  {
    const FunctionDecl *def = nullptr;
    if (trusted_reason(f) || (f->isDefined(def) && trusted_reason(def)))
      return true;
    if (!def)
      return false;
    if (unit.profile_of(def) != Profile::Strict)
      return true;
    TrustedInside look;
    look.sm = &unit.ctx.getSourceManager();
    // Its initializers too, so not only the body.
    look.TraverseDecl(const_cast<FunctionDecl *>(def));
    return look.found;
  }

  auto Needs::text() const -> std::string
  {
    std::string out;
    for (const auto &[i, sync] : marks)
      out += (sync ? "sync " : "send ") + std::to_string(i) + ";";
    return out;
  }

  auto written_index(const FunctionDecl *written, const FunctionDecl *actual, unsigned i) -> std::optional<unsigned>
  {
    const unsigned w = written->getNumParams();
    const unsigned a = actual->getNumParams();
    std::optional<unsigned> pack;
    for (unsigned k = 0; k < w; ++k)
      if (written->getParamDecl(k)->isParameterPack())
      {
        if (pack)
          return i < *pack ? std::optional(i) : std::nullopt; // Where one ends cannot be seen.
        pack = k;
      }
    if (!pack || i < *pack)
      return i < w ? std::optional(i) : std::nullopt;
    const unsigned length = a + 1 - w;
    return i < *pack + length ? *pack : i - length + 1;
  }

  auto needs_of(const FunctionDecl *f) -> Needs
  {
    Needs needs;
    const auto look = [&](const Decl *d, int i) {
      if (d->hasAttrs())
        for (const auto *a : d->specific_attrs<AnnotateAttr>())
          if (a->getAnnotation() == "au::needs_send" || a->getAnnotation() == "au::needs_sync")
            needs.marks.insert({i, a->getAnnotation() == "au::needs_sync"});
    };
    // Every declaration counts, because a caller may only see the one without the mark.
    for (const FunctionDecl *written : pattern_of(f)->redecls())
    {
      look(written, -1);
      for (unsigned i = 0; i < f->getNumParams(); ++i)
        if (const auto w = written_index(written, f, i))
          look(written->getParamDecl(*w), static_cast<int>(i));
        else
          for (const ParmVarDecl *p : written->parameters())
            if (p->isParameterPack())
              look(p, static_cast<int>(i));
    }
    return needs;
  }

  auto check_threads(Unit &unit, const FunctionDecl *f, ArrayRef<const Expr *> args, SourceLocation loc) -> void
  {
    Needs needs = needs_of(f);
    bool guessed = false;
    if (needs.marks.empty())
    {
      const FunctionDecl *def = nullptr;
      if (!f->isDefined(def) || !has_trusted_code(unit, def))
        return;
      Starts starts;
      starts.TraverseDecl(const_cast<FunctionDecl *>(def));
      if (!starts.found)
        return;
      guessed = true;
      if (const auto *m = dyn_cast<CXXMethodDecl>(f); m && !m->isStatic() && !isa<CXXConstructorDecl>(m))
        needs.marks = {{-1, false}, {-1, true}};
      for (unsigned i = 0; i < f->getNumParams(); ++i)
        needs.marks.insert({{static_cast<int>(i), false}, {static_cast<int>(i), true}});
    }
    std::set<int> reported;
    for (const auto &[i, sync] : needs.marks)
    {
      QualType t;
      if (i < 0)
      {
        const auto *m = dyn_cast<CXXMethodDecl>(f);
        if (!m || m->isStatic())
          continue;
        t = m->getFunctionObjectParameterType();
      }
      else
        t = f->getParamDecl(static_cast<unsigned>(i))->getType();
      // What counts is the value itself, not the reference it was passed by.
      t = t.getNonReferenceType();
      if (t->isArrayType())
        t = unit.ctx.getDecayedType(t);
      const std::string why = Threads(unit, loc).why_not(t, sync);
      if (why.empty() || !reported.insert(i).second)
        continue;
      const bool has_arg = i >= 0 && static_cast<size_t>(i) < args.size();
      std::vector<Note> notes = {unit.note(f->getLocation(), "it is declared here")};
      unit.error(has_arg ? args[static_cast<size_t>(i)]->getExprLoc() : loc, sync ? "not-sync" : "not-send",
                 "'" + f->getQualifiedNameAsString() + "' " +
                     (guessed ? "starts a thread without saying what it needs, so this must be safe to use there. But "
                      : sync  ? "lets several threads use this at the same time, but "
                              : "hands this to another thread, but ") +
                     why +
                     (guessed ? ". If this does not go to the thread, mark what does with AU_NEEDS_SEND or "
                                "AU_NEEDS_SYNC"
                              : ""),
                 notes);
    }
  }

  auto check_shared_global(Unit &unit, const VarDecl *v) -> void
  {
    // One that is not const cannot be used at all, and each thread has its own of a thread_local one.
    if (!v->hasGlobalStorage() || v->getTLSKind() != VarDecl::TLS_None || v->getType()->isDependentType() ||
        !v->getType().getNonReferenceType().isConstQualified())
      return;
    if (const std::string why = Threads(unit, v->getLocation()).why_not(v->getType().getNonReferenceType(), true);
        !why.empty())
      unit.error(v->getLocation(), "not-sync", "every thread can use '" + v->getNameAsString() + "', but " + why);
  }

  auto check_thread_marks(Unit &unit, const CXXRecordDecl *r) -> void
  {
    if (r->isLambda() || !r->isThisDeclarationADefinition() || unit.profile_of(r) == Profile::System)
      return;
    if (pattern_of(r) == r)
      for (const bool sync : {false, true})
        if (const auto m = mark_of(r, sync))
        {
          const std::string name = sync ? "AU_SYNC" : "AU_SEND";
          if (m->reason.empty())
            unit.error(r->getLocation(), "trusted-reason", name + " must say why: " + name + "(\"reason\")");
          if (!m->args.empty() && m->args != "send" && m->args != "sync" && m->args != "any")
            unit.error(r->getLocation(), "spec",
                       name + " takes send, sync or any after its reason: what the type arguments must be");
          unit.results.trusted.push_back(
              {unit.position(r->getLocation()), name + " of " + r->getNameAsString(), m->reason});
        }
    if (const auto reason = pattern_of(r) == r ? sortable_reason(r) : std::nullopt)
    {
      if (reason->empty())
        unit.error(r->getLocation(), "trusted-reason", "AU_SORTABLE must say why: AU_SORTABLE(\"reason\")");
      unit.results.trusted.push_back(
          {unit.position(r->getLocation()), "AU_SORTABLE of " + r->getNameAsString(), *reason});
    }
    if (r->isDependentContext())
      return;
    // What a base class says holds for every class derived from it, because a reference does not show which it is.
    std::set<bool> promised;
    r->forallBases([&](const CXXRecordDecl *b) {
      for (const bool sync : {false, true})
        if (b->isPolymorphic() && mark_of(b, sync))
          promised.insert(sync);
      return true;
    });
    for (const bool sync : promised)
      if (const std::string why = Threads(unit, r->getLocation()).why_not(unit.ctx.getCanonicalTagType(r), sync);
          !why.empty())
        unit.error(r->getLocation(), sync ? "not-sync" : "not-send",
                   std::string("a base class says ") + (sync ? "AU_SYNC" : "AU_SEND") + " for this class too, but " +
                       why);
  }

  auto thread_marks_text(const CXXRecordDecl *r) -> std::string
  {
    std::string out;
    for (const bool sync : {false, true})
      if (const auto m = mark_of(r, sync))
        out += (sync ? "|sync " : "|send ") + m->args;
    if (sortable_reason(r))
      out += "|sortable";
    return out;
  }
} // namespace av
