// auxid-validator: borrow checking for Strict files.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// How it works
//
// Each function is checked alone, against the signatures of what it calls. The checker walks the body in
// order, keeping for every variable the set of borrows it holds.
//
// - A LOAN is one borrow of one place (a variable, or part of one), either shared or mutable.
// - An access that conflicts with a loan ENDS it: any write, or a read while the loan is mutable. So does
//   the end of the variable's life.
// - Using something that holds an ended loan is the error. A loan nobody uses again may end freely.
// - A REGION stands for a borrow the caller made: one per lifetime name in the signature.
//
// Because loans end first and errors come at the use, no separate analysis of what is still needed later is
// required. Branches are joined.
//
// A loop body is walked again and again, each time from everything any earlier round could have left behind,
// until a round adds nothing new. The borrows of earlier rounds are kept apart from those of the current one:
// otherwise making a borrow again would seem to bring back the one a variable still holds from the round before.
//
// Anything not listed here is an error in a Strict file. That is what soundness rests on: when adding a case,
// the question is not whether it is useful but whether it can hide a borrow.

#include "common.hpp"
#include "tables.hpp"

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Lex/Lexer.h>

#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/SaveAndRestore.h>

#include <functional>
#include <memory>

using namespace clang;

namespace av
{
  namespace
  {
    constexpr const char *UNNAMED_CONTAINER = "only iterators of a container that has a name";

    // An iterator of a container without a name leads to more errors wherever it is used. They say nothing new, and
    // some of them give advice that does not help. `from` is where the errors of the function begin.
    auto leave_out_follow_ups(std::vector<Diagnostic> &all, size_t from) -> void
    {
      const auto begin = all.begin() + static_cast<std::ptrdiff_t>(from);
      const auto first = std::find_if(begin, all.end(), [](const Diagnostic &d) {
        return d.error && StringRef(d.text).starts_with(UNNAMED_CONTAINER);
      });
      if (first == all.end())
        return;
      all.erase(std::remove_if(first + 1, all.end(),
                               [](const Diagnostic &d) {
                                 const StringRef text = d.text;
                                 return text == "it is not clear that both iterators belong to one container" ||
                                        text == "it is not clear which container this iterator belongs to" ||
                                        (d.rule == "maybe-empty" && text.contains("' may be at the end,"));
                               }),
                all.end());
    }

    // Loans are 0 and up. Regions are negative.
    using Ids = std::set<int>;
    using Slots = std::map<std::string, Ids>;

    auto add(Ids &to, const Ids &from) -> void
    {
      to.insert(from.begin(), from.end());
    }

    auto all_of(const Slots &slots) -> Ids
    {
      Ids r;
      for (const auto &[_, ids] : slots)
        add(r, ids);
      return r;
    }

    // ---- Types ------------------------------------------------------------------------------------

    auto record_of(QualType t) -> const CXXRecordDecl *
    {
      const CXXRecordDecl *r = t->getAsCXXRecordDecl();
      return r && r->getDefinition() ? r->getDefinition() : r;
    }

    // libstdc++ has the iterators of its containers in a second namespace.
    auto is_library(const DeclContext *dc) -> bool
    {
      const auto *ns = dyn_cast<NamespaceDecl>(dc);
      return dc->isStdNamespace() ||
             (ns && ns->getParent()->getRedeclContext()->isTranslationUnit() && ns->getName() == "__gnu_cxx");
    }

    // Also true for members of library classes, which Decl::isInStdNamespace is not.
    auto in_std(const Decl *d) -> bool
    {
      const DeclContext *dc = d->getDeclContext()->getEnclosingNamespaceContext();
      while (dc->isNamespace() && !is_library(dc))
        dc = dc->getParent()->getEnclosingNamespaceContext();
      return is_library(dc);
    }

    auto std_name(const CXXRecordDecl *r) -> std::string
    {
      if (!r || !in_std(r))
        return {};
      // A class in a namespace of its own, such as filesystem, is not one of those that the model names.
      const DeclContext *dc = r->getDeclContext()->getEnclosingNamespaceContext();
      while (dc->isInlineNamespace())
        dc = dc->getParent()->getEnclosingNamespaceContext();
      const auto *ns = dyn_cast<NamespaceDecl>(dc);
      return ns && !is_library(ns) ? ns->getNameAsString() + "::" + r->getNameAsString() : r->getNameAsString();
    }

    auto is_view(const CXXRecordDecl *r) -> bool
    {
      return listed(Names::View, std_name(r));
    }

    auto lifetimes_of(const CXXRecordDecl *r) -> std::vector<std::string>;

    // What std::format and fmt::format take. It is a view of the text, and its type arguments only describe the
    // values that are printed.
    auto is_format_string(const CXXRecordDecl *r) -> bool
    {
      if (!r || !r->getIdentifier())
        return false;
      if (std_name(r) == "basic_format_string")
        return true;
      const DeclContext *dc = r->getDeclContext();
      while (dc->isInlineNamespace())
        dc = dc->getParent();
      const auto *ns = dyn_cast<NamespaceDecl>(dc);
      if (r->getName() != "fstring" || !ns || ns->getName() != "fmt" ||
          !ns->getParent()->getRedeclContext()->isTranslationUnit() || !r->hasDefinition())
        return false;
      // Anyone can write a class with this name, and one that holds its type arguments is something else.
      return lifetimes_of(r).empty() && r->getNumBases() == 0 &&
             llvm::none_of(pattern_of(r)->fields(), [](const FieldDecl *f) { return f->getType()->isDependentType(); });
    }

    // A span that can change what it refers to: a mutable borrow that is a value. Whoever copies it borrows it.
    auto is_mutable_span(QualType t) -> bool
    {
      const CXXRecordDecl *r = record_of(t.getNonReferenceType());
      return std_name(r) == "span" &&
             !cast<ClassTemplateSpecializationDecl>(r)->getTemplateArgs()[0].getAsType().isConstQualified();
    }

    // The library's streams that own their text or file, and so can be made by Strict code.
    auto owns_stream(const CXXRecordDecl *r) -> bool
    {
      return listed(Names::OwnsStream, std_name(r));
    }

    auto is_stream(const CXXRecordDecl *r) -> bool
    {
      return owns_stream(r) || listed(Names::Stream, std_name(r));
    }

    // The library makes sure that several threads can write to these at once.
    auto is_standard_output(const VarDecl *v) -> bool
    {
      return in_std(v) && listed(Names::StandardOutput, v->getNameAsString());
    }

    // The standard library classes the model covers.
    auto is_modelled(const CXXRecordDecl *r) -> bool
    {
      return listed(Names::Modelled, std_name(r)) || is_stream(r);
    }

    // The library's maps and sets.
    auto is_map(const std::string &name) -> bool
    {
      return StringRef(name).ends_with("map");
    }

    auto is_table(const CXXRecordDecl *r) -> bool
    {
      return listed(Names::Table, std_name(r));
    }

    // What the library uses if nothing else is said.
    auto is_default_policy(QualType t) -> bool
    {
      return listed(Names::DefaultPolicy, std_name(record_of(t)));
    }

    // The type arguments of a class template, with packs flattened.
    auto type_args(const CXXRecordDecl *r) -> std::vector<QualType>
    {
      std::vector<QualType> types;
      const auto add = [&](const TemplateArgument &a) {
        if (a.getKind() == TemplateArgument::Type)
          types.push_back(a.getAsType());
      };
      if (const auto *spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(r))
        for (const auto &arg : spec->getTemplateArgs().asArray())
        {
          if (arg.getKind() != TemplateArgument::Pack)
            add(arg);
          else
            llvm::for_each(arg.pack_elements(), add);
        }
      return types;
    }

    // Library classes whose types do not show the rules for using them, or that are positions in something else.
    auto has_hidden_rules(const std::string &name) -> bool
    {
      const StringRef n = name;
      return listed(Names::HiddenRules, name) || n.ends_with("_distribution") || n.starts_with("in_place") ||
             n.contains("iterator") || n.ends_with("_iter");
    }

    // True when nothing inside a library type is a pointer or a reference, except what is in `shown`: the types
    // that its template arguments show. Such an object cannot borrow anything behind the checker's back.
    auto is_plain(QualType t, const std::set<const Type *> &shown, std::set<const Type *> &seen) -> bool
    {
      t = t.getCanonicalType().getUnqualifiedType();
      if (shown.count(t.getTypePtr()) || !seen.insert(t.getTypePtr()).second)
        return true;
      const auto plain = [&](QualType x) { return is_plain(x, shown, seen); };
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return plain(a->getElementType());
      if (const auto *a = dyn_cast<AtomicType>(t.getTypePtr()))
        return plain(a->getValueType());
      if (t->isNullPtrType())
        return false;
      if (t->isBuiltinType() || t->isEnumeralType())
        return true;
      const CXXRecordDecl *r = record_of(t);
      if (!r || !r->hasDefinition() || r->isUnion() || r->isLambda() || r->isPolymorphic() ||
          !lifetimes_of(r).empty() || !is_foreign(r))
        return false;
      if (is_modelled(r))
      {
        const std::string n = std_name(r);
        if (is_view(r) || n == "initializer_list" || n == "source_location")
          return false;
        return is_default_policy(t) || llvm::all_of(type_args(r), plain);
      }
      return llvm::all_of(r->bases(),
                          [&](const CXXBaseSpecifier &b) { return !b.isVirtual() && plain(b.getType()); }) &&
             llvm::all_of(r->fields(), [&](const FieldDecl *f) {
               // An atomic is mutable inside, but its functions that change it are not const.
               const bool atomic = r->getName().starts_with("__atomic") || r->getName().starts_with("_Atomic_");
               return (atomic || !f->isMutable()) && plain(f->getType());
             });
    }

    // A library class outside the model that can be used by assuming the worst about every call, because it cannot
    // hold a borrow that its template arguments do not show.
    auto is_owner(const CXXRecordDecl *r) -> bool
    {
      const std::string n = std_name(r);
      if (n.empty() || is_modelled(r) || has_hidden_rules(n) || !r->hasDefinition() || !is_foreign(r))
        return false;
      static std::map<const CXXRecordDecl *, bool> known; // Cleared with each translation unit.
      static unsigned of = 0;
      if (std::exchange(of, unit_number()) != unit_number())
        known.clear();
      const auto [it, added] = known.emplace(r, false);
      if (!added)
        return it->second;
      // A container inside another one has to be the library's own.
      if (listed(Names::OnlyElements, n))
      {
        const auto plain_allocator = [](const CXXRecordDecl *c) {
          const auto types = type_args(c);
          return types.size() == 2 && std_name(record_of(types[1])) == "allocator";
        };
        const CXXRecordDecl *under =
            (n == "queue" || n == "stack") && type_args(r).size() == 2 ? record_of(type_args(r)[1]) : nullptr;
        const bool inner = n == "variant" || (n == "deque" && plain_allocator(r)) ||
                           ((std_name(under) == "deque" || std_name(under) == "vector") && plain_allocator(under));
        return known[r] = inner;
      }
      std::set<const Type *> shown;
      for (const QualType t : type_args(r))
        shown.insert(t.getCanonicalType().getUnqualifiedType().getTypePtr());
      std::set<const Type *> seen;
      const bool owner =
          listed(Names::SelfContained, n) || is_plain(r->getASTContext().getCanonicalTagType(r), shown, seen);
      return known[r] = owner;
    }

    auto is_function_pointer(QualType t) -> bool
    {
      return t.getNonReferenceType()->isFunctionPointerType();
    }

    // True for a class of another library, such as a vector of three floats, that is nothing but numbers. Its bytes
    // are all there is to it: no pointer that could dangle, and no code that runs when it is copied or destroyed.
    // Strict code can hold and copy it, and use its public members. Its functions and constructors stay foreign.
    auto is_foreign_numbers(const CXXRecordDecl *r, unsigned depth = 0) -> bool
    {
      if (!r || !r->hasDefinition() || depth > 16)
        return false;
      r = r->getDefinition();
      if (in_std(r) || r->isDependentType() || r->isInvalidDecl() || r->isUnion() || r->isLambda() ||
          r->isPolymorphic() || r->hasAttr<PackedAttr>() || !lifetimes_of(r).empty() || !is_foreign(r))
        return false;
      // Its own copy could do anything, and its own default constructor could leave numbers unset. The compiler calls
      // both where nobody wrote a call.
      if (!r->isTriviallyCopyable() || (r->hasDefaultConstructor() && !r->hasTrivialDefaultConstructor()))
        return false;
      for (const CXXMethodDecl *m : r->methods())
        if (const auto op = m->getOverloadedOperator();
            op == OO_New || op == OO_Array_New || op == OO_Delete || op == OO_Array_Delete || op == OO_Amp)
          return false;
      const auto numbers = [&](QualType t) {
        t = t.getCanonicalType();
        if (t.isVolatileQualified())
          return false;
        while (const auto *a = r->getASTContext().getAsConstantArrayType(t))
          t = a->getElementType().getCanonicalType();
        if (t->isAtomicType() || t->isVectorType())
          return false;
        return t->isArithmeticType() || t->isEnumeralType() || is_foreign_numbers(record_of(t), depth + 1);
      };
      return llvm::all_of(r->bases(),
                          [&](const CXXBaseSpecifier &b) { return !b.isVirtual() && numbers(b.getType()); }) &&
             llvm::all_of(r->fields(), [&](const FieldDecl *f) {
               return !f->isMutable() && !f->hasAttr<PackedAttr>() && numbers(f->getType());
             });
    }

    // The library classes that Strict code can use.
    auto is_known(const CXXRecordDecl *r) -> bool
    {
      return is_modelled(r) || is_owner(r);
    }

    auto lifetimes_of(const CXXRecordDecl *r) -> std::vector<std::string>
    {
      std::vector<std::string> names;
      const CXXRecordDecl *p = pattern_of(r);
      if (p->hasAttrs())
        for (const auto *a : p->specific_attrs<AnnotateAttr>())
        {
          StringRef text = a->getAnnotation();
          if (text.consume_front("au::lifetime:"))
            names.push_back(text.str());
        }
      return names;
    }

    auto param_slot(const NamedDecl *param) -> std::string
    {
      return "<" + param->getNameAsString() + ">";
    }

    auto type_params(const CXXRecordDecl *r) -> const TemplateParameterList *
    {
      const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r);
      return spec ? spec->getSpecializedTemplate()->getTemplateParameters() : nullptr;
    }

    auto slots_of(QualType t) -> std::vector<std::string>;

    // True when an allocator holds a borrow, for example of an arena. That it names the element type means nothing.
    auto allocator_borrows(QualType allocator, QualType element) -> bool
    {
      const CXXRecordDecl *r = record_of(allocator);
      if (is_default_policy(allocator))
        return false;
      if (!r || !lifetimes_of(r).empty())
        return r != nullptr;
      if (const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r))
        for (const auto &arg : spec->getTemplateArgs().asArray())
          if (arg.getKind() == TemplateArgument::Type &&
              arg.getAsType().getCanonicalType() != element.getCanonicalType() && !slots_of(arg.getAsType()).empty())
            return true;
      return false;
    }

    // True for the allocator, traits and deleter parameters of a library class.
    auto is_policy(const CXXRecordDecl *r, unsigned i) -> bool
    {
      return i > (is_table(r) && is_map(std_name(r)) ? 1 : 0) && is_modelled(r) && std_name(r) != "pair";
    }

    // An iterator of a vector or a string.
    auto is_index_position(QualType t) -> bool
    {
      return listed(Names::IndexPosition, std_name(record_of(t.getNonReferenceType().getCanonicalType())));
    }

    // An iterator of a vector, a string, a map or a set.
    auto is_position(QualType t) -> bool
    {
      return is_index_position(t) ||
             listed(Names::NodePosition, std_name(record_of(t.getNonReferenceType().getCanonicalType())));
    }

    // The type that a library class calls `name`.
    auto type_in(const CXXRecordDecl *r, StringRef name) -> QualType
    {
      for (const NamedDecl *d : r->getDefinition()->lookup(&r->getASTContext().Idents.get(name)))
        if (const auto *t = dyn_cast<TypedefNameDecl>(d))
          return r->getASTContext().getTypedefType(ElaboratedTypeKeyword::None, std::nullopt, t).getCanonicalType();
      return {};
    }

    // What such an iterator leads to.
    auto element_at(QualType t) -> QualType
    {
      const auto *spec = cast<ClassTemplateSpecializationDecl>(record_of(t.getNonReferenceType().getCanonicalType()));
      // The first argument is a pointer in libc++ and libstdc++, and something of its own in Microsoft's library.
      const QualType first = spec->getTemplateArgs()[0].getAsType();
      if (!is_index_position(t) || !first->isPointerType())
        return type_in(spec, "reference").getNonReferenceType();
      return first->getPointeeType().getCanonicalType();
    }

    // The slots of a type: the separate places where a value of it can hold borrows.
    //   a pointer or a view      one, named ""
    //   AU_LIFETIME(a) class     one per lifetime, named "a"
    //   a lambda                 one for everything it captured, named "[]"
    //   a class template         one per type parameter whose argument holds borrows, named "<T>"
    // References are not included; what they refer to is tracked apart, as `outer`.
    auto slots_of(QualType t) -> std::vector<std::string>
    {
      t = t.getNonReferenceType().getCanonicalType();
      if (is_function_pointer(t))
        return {}; // Functions are never gone.
      if (t->isPointerType() || t->isNullPtrType())
        return {""};
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return slots_of(a->getElementType()).empty() ? std::vector<std::string>{} : std::vector<std::string>{""};
      const CXXRecordDecl *r = record_of(t);
      if (!r)
        return {};
      if (is_view(r) || is_format_string(r))
        return {""};
      if (r->isLambda())
        return r->captures().empty() ? std::vector<std::string>{} : std::vector<std::string>{"[]"};
      // These name a type but never hold a value of it.
      if (is_default_policy(t))
        return {};
      if (is_position(t))
        return {""};
      std::vector<std::string> names = lifetimes_of(r);
      if (const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r))
      {
        const TemplateParameterList *params = type_params(r);
        const auto &args = spec->getTemplateArgs();
        for (unsigned i = 0; i < args.size() && i < params->size(); ++i)
          if (args[i].getKind() == TemplateArgument::Pack)
          {
            if (llvm::any_of(args[i].pack_elements(), [](const TemplateArgument &a) {
                  return a.getKind() == TemplateArgument::Type && !slots_of(a.getAsType()).empty();
                }))
              names.push_back(param_slot(params->getParam(i)));
          }
          else if (args[i].getKind() == TemplateArgument::Type &&
                   (is_policy(r, i) ? allocator_borrows(args[i].getAsType(), args[0].getAsType())
                                    : !slots_of(args[i].getAsType()).empty()))
            names.push_back(param_slot(params->getParam(i)));
      }
      return names;
    }

    // True when destroying the value runs code that may use its borrows.
    auto drop_uses(QualType t) -> bool
    {
      t = t.getCanonicalType();
      if (slots_of(t).empty() || is_position(t))
        return false;
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return drop_uses(a->getElementType());
      const CXXRecordDecl *r = record_of(t);
      if (!r)
        return false;
      if (r->isLambda())
        return llvm::any_of(r->fields(), [](const FieldDecl *f) {
          return !f->getType()->isReferenceType() && drop_uses(f->getType());
        });
      if (!is_modelled(r))
        return !r->hasTrivialDestructor();
      if (const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r))
        for (unsigned i = 0; i < spec->getTemplateArgs().size(); ++i)
          if (const auto &arg = spec->getTemplateArgs()[i]; arg.getKind() == TemplateArgument::Type)
            // Memory goes back to a borrowed allocator, even when the elements need nothing.
            if (is_policy(r, i) ? allocator_borrows(arg.getAsType(), spec->getTemplateArgs()[0].getAsType())
                                : drop_uses(arg.getAsType()))
              return true;
      return false;
    }

    // Other owners may be using what a shared_ptr leads to, so it can only be read.
    auto is_shared(QualType t) -> bool
    {
      return std_name(record_of(t.getNonReferenceType().getCanonicalType())) == "shared_ptr";
    }

    auto is_smart(QualType t) -> bool
    {
      return is_shared(t) || std_name(record_of(t.getNonReferenceType().getCanonicalType())) == "unique_ptr";
    }

    // Library classes whose elements are in no other object, and are gone when it is.
    auto holds_itself(QualType t) -> bool
    {
      const CXXRecordDecl *r = record_of(t.getNonReferenceType().getCanonicalType());
      return listed(Names::ElementsInside, std_name(r));
    }

    // A value that has to be checked before it is used, because it may be empty.
    auto may_be_empty(QualType t) -> bool
    {
      return is_smart(t) || is_function_pointer(t);
    }

    auto is_null(const Expr *e) -> bool;
    auto object_of(const CXXMemberCallExpr *c) -> const Expr *;

    // Adds the members that `e`, the condition of an AU_INVARIANT, says are not empty: `m_p`, `m_p != nullptr`, and
    // several of those joined by &&. In a template this is the code as written.
    auto add_promised(const Expr *e, std::set<const FieldDecl *> &out) -> void
    {
      e = e->IgnoreParenImpCasts();
      if (const auto *c = dyn_cast<ExprWithCleanups>(e))
        return add_promised(c->getSubExpr(), out);
      if (const auto *c = dyn_cast<ExplicitCastExpr>(e))
        return add_promised(c->getSubExpr(), out);
      if (const auto *c = dyn_cast<CXXRewrittenBinaryOperator>(e))
      {
        if (c->getOperator() != BO_NE)
          return;
        const auto sides = c->getDecomposedForm();
        if (is_null(sides.RHS) || is_null(sides.LHS))
          add_promised(is_null(sides.RHS) ? sides.LHS : sides.RHS, out);
        return;
      }
      const Expr *a = nullptr;
      const Expr *b = nullptr;
      if (const auto *c = dyn_cast<BinaryOperator>(e))
      {
        if (c->getOpcode() == BO_LAnd)
        {
          add_promised(c->getLHS(), out);
          add_promised(c->getRHS(), out);
          return;
        }
        if (c->getOpcode() != BO_NE)
          return;
        a = c->getLHS();
        b = c->getRHS();
      }
      else if (const auto *o = dyn_cast<CXXOperatorCallExpr>(e))
      {
        if (o->getOperator() != OO_ExclaimEqual || o->getNumArgs() != 2)
          return;
        a = o->getArg(0);
        b = o->getArg(1);
      }
      if (a)
      {
        if (is_null(b) || is_null(a))
          add_promised(is_null(b) ? a : b, out);
        return;
      }
      if (const auto *c = dyn_cast<CXXMemberCallExpr>(e);
          c && c->getMethodDecl() && isa<CXXConversionDecl>(c->getMethodDecl()))
        return add_promised(object_of(c), out);
      if (const auto *m = dyn_cast<MemberExpr>(e); m && isa<CXXThisExpr>(m->getBase()->IgnoreParenImpCasts()))
        if (const auto *f = dyn_cast<FieldDecl>(m->getMemberDecl()))
          out.insert(f->getCanonicalDecl());
    }

    // The members that a class promises are never empty, as in AU_INVARIANT(m_impl != nullptr).
    auto promises_of(const CXXRecordDecl *r) -> std::vector<const FieldDecl *>
    {
      std::vector<const FieldDecl *> out;
      if (!r || !r->hasDefinition() || r->isLambda() || in_std(r))
        return out;
      std::set<const FieldDecl *> named;
      for (const CXXMethodDecl *m : invariants_of(pattern_of(r)))
        if (const auto *body = dyn_cast_or_null<CompoundStmt>(m->getBody()); body && body->size() == 1)
          if (const auto *ret = dyn_cast<ReturnStmt>(body->body_front()); ret && ret->getRetValue())
            add_promised(ret->getRetValue(), named);
      if (!named.empty())
        for (const FieldDecl *f : r->getDefinition()->fields())
          if (named.count(pattern_of(f)->getCanonicalDecl()) && may_be_empty(f->getType()) &&
              !f->getType()->isReferenceType())
            out.push_back(f);
      return out;
    }

    auto is_promised(const FieldDecl *f) -> bool
    {
      return may_be_empty(f->getType()) && llvm::is_contained(promises_of(dyn_cast<CXXRecordDecl>(f->getParent())), f);
    }

    // True when a part of such an object can be empty after a move, although a class promises that it is not.
    auto holds_promise(QualType t) -> bool
    {
      t = t.getCanonicalType();
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return holds_promise(a->getElementType());
      const CXXRecordDecl *r = record_of(t);
      if (!r || t->isReferenceType() || t->isPointerType() || !r->hasDefinition())
        return false;
      if (in_std(r))
      {
        // Moving from the others leaves nothing in them.
        return listed(Names::KeepsPromise, std_name(r)) && llvm::any_of(type_args(r), holds_promise);
      }
      r = r->getDefinition();
      return !promises_of(r).empty() ||
             llvm::any_of(r->fields(), [](const FieldDecl *f) { return holds_promise(f->getType()); }) ||
             llvm::any_of(r->bases(), [](const CXXBaseSpecifier &b) { return holds_promise(b.getType()); });
    }

    auto gives_full(const FunctionDecl *f, int depth) -> bool;

    // True for make_unique, make_shared and functions like them, which never give something empty.
    auto makes_full(const Expr *e, int depth = 0) -> bool
    {
      for (;;)
      {
        e = e->IgnoreImplicit()->IgnoreParens();
        const auto *c = dyn_cast<CXXConstructExpr>(e);
        if (!c || c->getNumArgs() != 1)
          break;
        e = c->getArg(0);
      }
      const auto *c = dyn_cast<CallExpr>(e);
      const FunctionDecl *f = c ? c->getDirectCallee() : nullptr;
      if (!f || !in_std(f))
        return f && gives_full(f, depth + 1);
      return f->getDeclName().isIdentifier() && (f->getName() == "make_unique" || f->getName() == "make_shared");
    }

    // Whether this says `result != nullptr`, maybe among other things.
    auto says_full(const Expr *e, const ParmVarDecl *result) -> bool
    {
      e = e->IgnoreParenCasts();
      const Expr *a = nullptr;
      const Expr *b = nullptr;
      if (const auto *o = dyn_cast<BinaryOperator>(e))
      {
        if (o->getOpcode() == BO_LAnd)
          return says_full(o->getLHS(), result) || says_full(o->getRHS(), result);
        if (o->getOpcode() != BO_NE)
          return false;
        a = o->getLHS();
        b = o->getRHS();
      }
      else if (const auto *c = dyn_cast<CXXOperatorCallExpr>(e);
               c && c->getOperator() == OO_ExclaimEqual && c->getNumArgs() == 2)
      {
        a = c->getArg(0);
        b = c->getArg(1);
      }
      if (!a)
        return false;
      const auto names = [&](const Expr *x) {
        const auto *d = dyn_cast<DeclRefExpr>(x->IgnoreParenImpCasts());
        return d && d->getDecl() == result;
      };
      return (names(a) && is_null(b)) || (names(b) && is_null(a));
    }

    // Whether what a function returns is never empty: every `return` gives something that is not. Trusted code is
    // believed about that if the function has an AU_ENSURES(r, r != nullptr).
    auto gives_full(const FunctionDecl *f, int depth) -> bool
    {
      constexpr int DEEPEST = 8;
      const FunctionDecl *def = nullptr;
      const auto *method = dyn_cast<CXXMethodDecl>(f);
      if (method && method->isVirtual()) // What overrides it may do something else.
        return false;
      if (depth > DEEPEST || f->getReturnType()->isReferenceType() || !may_be_empty(f->getReturnType()) ||
          !f->isDefined(def))
        return false;
      const auto *body = dyn_cast_or_null<CompoundStmt>(def->getBody());
      if (!body)
        return false;
      const bool promised = llvm::any_of(body->body(), [](const Stmt *s) {
        if (spec_kind(s) != Spec::Ensures)
          return false;
        const auto *call = cast<CallExpr>(cast<Expr>(s)->IgnoreImplicit());
        const auto *lambda = dyn_cast<LambdaExpr>(call->getArg(0)->IgnoreImplicit());
        const auto *says = lambda ? dyn_cast_or_null<CompoundStmt>(lambda->getCallOperator()->getBody()) : nullptr;
        const auto *ret = says && says->size() == 1 ? dyn_cast<ReturnStmt>(says->body_front()) : nullptr;
        return ret && ret->getRetValue() && lambda->getCallOperator()->getNumParams() == 1 &&
               says_full(ret->getRetValue(), lambda->getCallOperator()->getParamDecl(0));
      });
      const SourceManager &sources = def->getASTContext().getSourceManager();
      if (trusted_reason(def))
        return promised;
      int returns = 0;
      const std::function<bool(const Stmt *)> good = [&](const Stmt *s) {
        if (!s || isa<LambdaExpr>(s))
          return true;
        if (const auto *r = dyn_cast<ReturnStmt>(s))
        {
          ++returns;
          return r->getRetValue() && makes_full(r->getRetValue(), depth);
        }
        if (const auto *a = dyn_cast<AttributedStmt>(s); a && promised && reason_in(a->getAttrs(), sources))
        {
          ++returns;
          return true;
        }
        return llvm::all_of(s->children(), good);
      };
      return good(body) && returns != 0;
    }

    // Whether these are two numbers that the compiler knows, and the first is not above the second.
    auto in_order(const Expr *low, const Expr *high, const ASTContext &ctx) -> bool
    {
      const auto known = [&](const Expr *e) -> std::optional<APValue> {
        e = e->IgnoreParenImpCasts();
        if (const auto *m = dyn_cast<MaterializeTemporaryExpr>(e))
          e = m->getSubExpr();
        Expr::EvalResult v;
        if (!e->EvaluateAsRValue(v, ctx) || v.HasSideEffects)
          return std::nullopt;
        return v.Val;
      };
      const auto a = known(low);
      const auto b = known(high);
      if (!a || !b)
        return false;
      if (a->isInt() && b->isInt())
        return llvm::APSInt::compareValues(a->getInt(), b->getInt()) <= 0;
      if (!a->isFloat() || !b->isFloat() || &a->getFloat().getSemantics() != &b->getFloat().getSemantics())
        return false;
      const auto order = a->getFloat().compare(b->getFloat());
      return order == llvm::APFloat::cmpLessThan || order == llvm::APFloat::cmpEqual;
    }

    // The arguments of a call from the one at `from` on, without those that nobody wrote.
    auto given_to(const CallExpr *c, unsigned from) -> std::vector<const Expr *>
    {
      std::vector<const Expr *> args;
      for (unsigned i = from; i < c->getNumArgs(); ++i)
        if (!isa<CXXDefaultArgExpr>(c->getArg(i)))
          args.push_back(c->getArg(i));
      return args;
    }

    // The object of a call. Microsoft's map, set and variant have functions in a base class, which the model does not
    // name, so this is the object before it is converted to that.
    auto object_of(const CXXMemberCallExpr *c) -> const Expr *
    {
      const Expr *e = c->getImplicitObjectArgument();
      const auto whole = [](QualType t) { return record_of(t->isPointerType() ? t->getPointeeType() : t); };
      while (const auto *cast = dyn_cast<ImplicitCastExpr>(e->IgnoreParens()))
      {
        if (cast->getCastKind() != CK_UncheckedDerivedToBase && cast->getCastKind() != CK_DerivedToBase)
          break;
        const CXXRecordDecl *r = whole(cast->getSubExpr()->getType());
        if (!r || (!is_modelled(r) && !is_owner(r)))
          break;
        e = cast->getSubExpr();
      }
      return e;
    }

    // Whether this names a container whose iterators the validator knows.
    auto is_container(const Expr *e) -> bool
    {
      const CXXRecordDecl *r = record_of(e->getType());
      return e->isLValue() && (std_name(r) == "vector" || std_name(r) == "basic_string" || is_table(r));
    }

    // The library object that is called here, such as std::ranges::sort or std::views::reverse. Empty if it is none
    // from the namespace `space`.
    auto object_called(const Expr *callee, StringRef space) -> std::string
    {
      const auto *ref = dyn_cast<DeclRefExpr>(callee->IgnoreParenImpCasts());
      const auto *v = ref ? dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
      if (!v || !in_std(v) || !v->hasGlobalStorage() || !v->getDeclName().isIdentifier())
        return {};
      const DeclContext *dc = v->getDeclContext();
      while (dc->isInlineNamespace())
        dc = dc->getParent();
      const auto *ns = dyn_cast<NamespaceDecl>(dc);
      return ns && ns->getName() == space ? v->getNameAsString() : std::string();
    }

    // A call of a library algorithm: std::sort(first, last, ...) or std::ranges::sort(container, ...).
    struct Algorithm
    {
      std::string name;
      const Expr *whole = nullptr;     // The container,
      std::vector<const Expr *> range; // or two iterators.
      std::vector<const Expr *> rest;
      QualType element;
    };

    auto algorithm_in(const CallExpr *c) -> std::optional<Algorithm>
    {
      Algorithm a;
      const FunctionDecl *f = c->getDirectCallee();
      const auto *o = dyn_cast<CXXOperatorCallExpr>(c);
      if (o && o->getOperator() == OO_Call)
        a.name = object_called(o->getArg(0), "ranges");
      else if (f && !o && !isa<CXXMethodDecl>(f) && f->getDeclContext()->isStdNamespace() &&
               f->getDeclName().isIdentifier())
        a.name = f->getNameAsString();
      const auto args = given_to(c, o ? 1 : 0);
      if (a.name.empty() || args.empty())
        return std::nullopt;
      if (o && is_container(args[0]))
      {
        a.whole = args[0];
        a.rest.assign(args.begin() + 1, args.end());
        const CXXRecordDecl *r = record_of(a.whole->getType());
        a.element = type_in(r, "value_type");
        if (!a.element.isNull() && a.whole->getType().isConstQualified())
          a.element = a.element.withConst();
        return a;
      }
      if (!is_position(args[0]->getType()))
        return std::nullopt;
      for (const Expr *e : args)
        (a.range.size() < 2 && a.rest.empty() && is_position(e->getType()) ? a.range : a.rest).push_back(e);
      a.element = element_at(args[0]->getType());
      return a;
    }

    // The call, if this is one of the library function `name`.
    auto named_call(const Expr *e, StringRef name) -> const CallExpr *
    {
      const auto *c = dyn_cast<CallExpr>(e->IgnoreParenImpCasts()->IgnoreImplicit());
      const FunctionDecl *f = c ? c->getDirectCallee() : nullptr;
      return f && f->getDeclContext()->isStdNamespace() && f->getDeclName().isIdentifier() && f->getName() == name &&
                     c->getNumArgs() != 0
                 ? c
                 : nullptr;
    }

    // Whether this is x.begin() of a container.
    auto begins(const Expr *e) -> bool
    {
      e = e->IgnoreParenImpCasts()->IgnoreImplicit();
      if (const auto *k = dyn_cast<CXXConstructExpr>(e); k && k->getNumArgs() == 1)
        e = k->getArg(0)->IgnoreParenImpCasts()->IgnoreImplicit();
      const auto *c = dyn_cast<CXXMemberCallExpr>(e);
      const CXXMethodDecl *m = c ? c->getMethodDecl() : nullptr;
      return m && in_std(m) && m->getDeclName().isIdentifier() &&
             (m->getName() == "begin" || m->getName() == "cbegin") && c->getNumArgs() == 0;
    }

    // std::less<>, std::ranges::greater and the like, which compare by the operators of the elements.
    auto is_natural_order(const Expr *e) -> bool
    {
      const std::string n = std_name(record_of(e->getType()));
      return n == "less" || n == "greater" || n == "ranges::less" || n == "ranges::greater";
    }

    // The member that `&Person::id` names, if `element` is a Person.
    auto member_named(const Expr *e, QualType element) -> const FieldDecl *
    {
      const auto *u = dyn_cast<UnaryOperator>(e->IgnoreParenImpCasts()->IgnoreImplicit());
      const auto *ref =
          u && u->getOpcode() == UO_AddrOf ? dyn_cast<DeclRefExpr>(u->getSubExpr()->IgnoreParens()) : nullptr;
      const auto *field = ref ? dyn_cast<FieldDecl>(ref->getDecl()) : nullptr;
      const CXXRecordDecl *r = record_of(element);
      return field && r && declaresSameEntity(field->getParent(), r) && !field->getType()->isReferenceType() ? field
                                                                                                             : nullptr;
    }

    // `v`, if this is `v | std::views::reverse`, or std::views::reverse(v). The same for the keys and values of a map.
    auto viewed(const Expr *e, std::vector<const Expr *> &calls) -> const Expr *
    {
      const auto *c = dyn_cast<CXXOperatorCallExpr>(e->IgnoreParenImpCasts()->IgnoreImplicit());
      if (!c || c->getNumArgs() != 2 || (c->getOperator() != OO_Pipe && c->getOperator() != OO_Call))
        return nullptr;
      const bool pipe = c->getOperator() == OO_Pipe;
      const Expr *over = c->getArg(pipe ? 0 : 1);
      const std::string name = object_called(c->getArg(pipe ? 1 : 0), "views");
      const CXXRecordDecl *r = record_of(over->getType());
      if (!over->isLValue() || (!listed(Names::WalkedByViews, std_name(r)) && !is_table(r)) ||
          !(name == "reverse" || ((name == "keys" || name == "values") && is_table(r))))
        return nullptr;
      calls.push_back(c);
      return over;
    }

    // The functions of the C library that only turn numbers into numbers, whatever they are.
    auto is_maths(const FunctionDecl *f) -> bool
    {
      if (f->getBuiltinID() == 0 || !f->isExternC() || !f->getDeclName().isIdentifier() || f->isVariadic() ||
          !f->getReturnType()->isArithmeticType() ||
          !llvm::all_of(f->parameters(), [](const ParmVarDecl *p) { return p->getType()->isArithmeticType(); }))
        return false;
      const std::string name = f->getNameAsString();
      // sqrtf and sqrtl are sqrt for other sizes.
      return listed(Names::Maths, name) ||
             ((name.back() == 'f' || name.back() == 'l') && listed(Names::Maths, name.substr(0, name.size() - 1)));
    }

    // Library functions that are only defined for some positions or for objects that are not empty. A hardened
    // library stops the program otherwise.
    auto has_precondition(const std::string &cls, const std::string &name) -> bool
    {
      return listed(cls == "optional" ? Names::NeedsValue : Names::NeedsElement, name);
    }

    // True when moving from a value leaves nothing in it. A class of this project may keep what it had.
    auto moved_out(QualType t) -> bool
    {
      return listed(Names::EmptyAfterMove, std_name(record_of(t.getCanonicalType())));
    }

    // The type arguments that say what a library class holds, leaving out allocators and the like.
    auto elements_of(const CXXRecordDecl *r) -> std::vector<QualType>
    {
      std::vector<QualType> types;
      if (r && !is_modelled(r))
      {
        for (const QualType t : type_args(r))
          types.push_back(t.getCanonicalType());
        return types;
      }
      if (const auto *spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(r))
        for (unsigned i = 0; i < spec->getTemplateArgs().size(); ++i)
          if (const auto &arg = spec->getTemplateArgs()[i]; arg.getKind() == TemplateArgument::Type && !is_policy(r, i))
            types.push_back(arg.getAsType().getCanonicalType());
      return types;
    }

    // Calls `see` for a type and, for library classes, everything it holds.
    auto each_held(QualType t, const std::function<void(QualType)> &see) -> void
    {
      t = t.getNonReferenceType().getCanonicalType();
      see(t);
      if (const CXXRecordDecl *r = record_of(t); r && in_std(r))
        for (const QualType e : elements_of(r))
          each_held(e, see);
    }

    auto user_class(QualType t) -> const CXXRecordDecl *
    {
      const CXXRecordDecl *r = record_of(t);
      return r && !in_std(r) && r->hasDefinition() ? r->getDefinition() : nullptr;
    }

    auto derives(const CXXRecordDecl *derived, const CXXRecordDecl *base) -> bool
    {
      return derived && base && derived->hasDefinition() && base->hasDefinition() &&
             (derived->getCanonicalDecl() == base->getCanonicalDecl() || derived->isDerivedFrom(base));
    }

    // True when an object of type `t` can own, somewhere inside it, an object of type `s`. A tree node can own
    // another tree node. A string cannot own a string.
    auto owns(QualType t, QualType s, std::set<const Type *> &seen) -> bool
    {
      t = t.getCanonicalType().getUnqualifiedType();
      if (!seen.insert(t.getTypePtr()).second)
        return false;
      const auto inside = [&](QualType x) {
        x = x.getCanonicalType().getUnqualifiedType();
        return x == s || derives(record_of(s), record_of(x)) || owns(x, s, seen);
      };
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return inside(a->getElementType());
      const CXXRecordDecl *r = record_of(t);
      if (!r || is_view(r))
        return false;
      if (llvm::any_of(type_args(r), inside))
        return true;
      if (in_std(r) || !r->hasDefinition())
        return false;
      for (const CXXBaseSpecifier &b : r->getDefinition()->bases())
        if (inside(b.getType()))
          return true;
      for (const FieldDecl *f : r->getDefinition()->fields())
        if (const QualType x = f->getType(); inside(x->isPointerType() ? x->getPointeeType() : x))
          return true;
      return false;
    }

    // True when assigning a whole value of this type replaces every borrow it held. An operator= that somebody
    // wrote may keep some.
    auto assigns_whole(QualType t, std::set<const Type *> &seen) -> bool
    {
      t = t.getCanonicalType().getUnqualifiedType();
      if (!seen.insert(t.getTypePtr()).second)
        return true;
      const auto whole = [&](QualType x) { return assigns_whole(x, seen); };
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return whole(a->getElementType());
      const CXXRecordDecl *r = record_of(t);
      if (!r || r->isLambda())
        return true;
      if (in_std(r))
        return llvm::all_of(elements_of(r), whole);
      if (!r->hasDefinition())
        return false;
      for (const CXXMethodDecl *m : r->methods())
        if ((m->isCopyAssignmentOperator() || m->isMoveAssignmentOperator()) && m->isUserProvided())
          return false;
      return llvm::all_of(r->bases(), [&](const CXXBaseSpecifier &b) { return whole(b.getType()); }) &&
             llvm::all_of(r->fields(), [&](const FieldDecl *f) { return whole(f->getType()); });
    }

    auto assigns_whole(QualType t) -> bool
    {
      std::set<const Type *> seen;
      return assigns_whole(t, seen);
    }

    // True when making a `t` with no arguments leaves something in it without a value.
    auto leaves_unset(QualType t) -> bool
    {
      t = t.getCanonicalType();
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return leaves_unset(a->getElementType());
      const CXXRecordDecl *r = record_of(t);
      if (!r)
        return !t->isReferenceType();
      // Strict code cannot use what is in a union, so whoever does answers for it.
      if (is_modelled(r) || !r->hasDefinition() || r->isUnion() || r->hasUserProvidedDefaultConstructor())
        return false;
      return llvm::any_of(r->bases(), [](const CXXBaseSpecifier &b) { return leaves_unset(b.getType()); }) ||
             llvm::any_of(r->fields(), [](const FieldDecl *f) {
               return !f->isUnnamedBitField() && !f->hasInClassInitializer() && leaves_unset(f->getType());
             });
    }

    // True when a statement has a `case` that belongs to a switch outside it.
    auto has_case(const Stmt *s) -> bool
    {
      if (!s || isa<SwitchStmt>(s) || isa<Expr>(s))
        return false;
      return isa<SwitchCase>(s) || llvm::any_of(s->children(), [](const Stmt *c) { return has_case(c); });
    }

    // Whether evaluating `e` makes something that has to be destroyed.
    auto makes_owner(const Stmt *s) -> bool
    {
      if (!s || isa<CompoundStmt>(s))
        return false; // A block cleans up after itself.
      if (const auto *d = dyn_cast<CXXDefaultArgExpr>(s))
        return makes_owner(d->getExpr());
      if (const auto *d = dyn_cast<CXXDefaultInitExpr>(s))
        return makes_owner(d->getExpr());
      if (const auto *e = dyn_cast<Expr>(s); e && e->isPRValue())
        if (const auto *r = e->getType()->getBaseElementTypeUnsafe()->getAsCXXRecordDecl();
            r && r->hasDefinition() && !r->hasTrivialDestructor())
          return true;
      return llvm::any_of(s->children(), [](const Stmt *c) { return makes_owner(c); });
    }

    // Finds the statement expressions `({ ... })` that can be checked. One can return in the middle of a larger
    // expression, and then it is not defined which other parts have run, and compilers have failed to destroy those
    // that had. So nothing else in the expression may need to be destroyed. Returns whether there is one in `s`.
    auto find_blocks(const Stmt *s, std::set<const StmtExpr *> &good, std::set<const StmtExpr *> &bad) -> bool
    {
      if (!s)
        return false;
      if (const auto *b = dyn_cast<StmtExpr>(s))
      {
        find_blocks(b->getSubStmt(), good, bad);
        good.insert(b);
        return true;
      }
      bool any = false;
      for (const Stmt *c : s->children())
      {
        std::set<const StmtExpr *> inside;
        if (!find_blocks(c, inside, bad))
        {
          good.insert(inside.begin(), inside.end());
          continue;
        }
        any = true;
        const bool alone = !isa<Expr>(s) || llvm::none_of(s->children(), [&](const Stmt *other) {
          return other != c && makes_owner(other);
        });
        (alone ? good : bad).insert(inside.begin(), inside.end());
      }
      return any && isa<Expr>(s);
    }

    // True for std::exception and every class of the library that is derived from it.
    auto is_exception(const CXXRecordDecl *r) -> bool
    {
      if (!r || !r->hasDefinition() || !in_std(r))
        return false;
      if (std_name(r) == "exception")
        return true;
      return llvm::any_of(r->getDefinition()->bases(),
                          [](const CXXBaseSpecifier &b) { return is_exception(record_of(b.getType())); });
    }

    // `nullptr` or NULL.
    auto is_null(const Expr *e) -> bool
    {
      // NULL is a plain 0 in Microsoft's library.
      const auto *cast = dyn_cast<ImplicitCastExpr>(e->IgnoreParens());
      return isa<CXXNullPtrLiteralExpr, GNUNullExpr>(e->IgnoreParenImpCasts()) ||
             (cast && cast->getCastKind() == CK_NullToPointer);
    }

    // True for a call to a function that never returns, and for a throw.
    auto never_returns(const Stmt *s) -> bool
    {
      if (const auto *a = dyn_cast_or_null<AttributedStmt>(s))
        return never_returns(a->getSubStmt());
      if (const auto *c = dyn_cast_or_null<CompoundStmt>(s))
        return !c->body_empty() && never_returns(c->body_back());
      const auto *e = dyn_cast_or_null<Expr>(s);
      const auto *call = e ? dyn_cast<CallExpr>(e->IgnoreParenImpCasts()->IgnoreImplicit()) : nullptr;
      return (call && call->getDirectCallee() && call->getDirectCallee()->isNoReturn()) ||
             (e && isa<CXXThrowExpr>(e->IgnoreParenImpCasts()->IgnoreImplicit()));
    }

    // Every lambda type inside a type, also behind a reference or a pointer.
    auto lambdas_in(QualType t, std::set<const CXXRecordDecl *> &out, std::set<const Type *> &seen) -> void
    {
      t = t.getCanonicalType().getUnqualifiedType();
      if (!seen.insert(t.getTypePtr()).second)
        return;
      const auto look = [&](QualType x) { lambdas_in(x, out, seen); };
      if (t->isReferenceType() || t->isPointerType())
        return look(t->getPointeeType());
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return look(a->getElementType());
      const CXXRecordDecl *r = record_of(t);
      if (!r)
        return;
      if (r->isLambda())
        out.insert(r);
      for (const QualType x : type_args(r))
        look(x);
      if (in_std(r) || !r->hasDefinition())
        return;
      for (const CXXBaseSpecifier &b : r->bases())
        look(b.getType());
      for (const FieldDecl *f : r->fields())
        look(f->getType());
    }

    auto lambdas_in(QualType t) -> std::set<const CXXRecordDecl *>
    {
      std::set<const CXXRecordDecl *> out;
      std::set<const Type *> seen;
      lambdas_in(t, out, seen);
      return out;
    }

    // True when a value of type `t` can have a lambda inside it.
    auto holds_lambda(QualType t) -> bool
    {
      return !lambdas_in(t).empty();
    }

    // True for a member like `std::string &out`: a mutable borrow, that lasts as long as the object.
    auto is_mutable_member(const FieldDecl *f) -> bool
    {
      const QualType t = f->getType();
      return t->isLValueReferenceType() && !t->getPointeeType().isConstQualified() &&
             !t->getPointeeType()->isFunctionType();
    }

    auto holds_mutable(QualType t, std::set<const Type *> &seen) -> bool
    {
      t = t.getNonReferenceType().getCanonicalType();
      if (!seen.insert(t.getTypePtr()).second)
        return false;
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return holds_mutable(a->getElementType(), seen);
      const CXXRecordDecl *r = record_of(t);
      if (!r)
        return false;
      const auto look = [&](QualType x) { return holds_mutable(x, seen); };
      if (llvm::any_of(type_args(r), look))
        return true;
      if (in_std(r) || !r->hasDefinition() || r->isLambda())
        return false;
      return llvm::any_of(r->bases(), [&](const CXXBaseSpecifier &b) { return look(b.getType()); }) ||
             llvm::any_of(r->fields(), [&](const FieldDecl *f) {
               return is_mutable_member(f) || is_mutable_span(f->getType()) ||
                      (!f->getType()->isReferenceType() && look(f->getType()));
             });
    }

    // True when a value of type `t` has such a member somewhere inside. A copy would give two ways to make a change.
    auto holds_mutable(QualType t) -> bool
    {
      std::set<const Type *> seen;
      return holds_mutable(t, seen);
    }

    // True when a value of type `t` can change what it borrows, but not while it is const. For a lambda, const
    // does not say that.
    auto respects_const(QualType t) -> bool
    {
      return holds_mutable(t) && !holds_lambda(t);
    }

    // True for a view, or a class with nothing but views and numbers, through which nothing can be changed.
    auto only_reads(QualType t) -> bool
    {
      t = t.getNonReferenceType().getCanonicalType();
      if (t->isArithmeticType() || t->isEnumeralType())
        return true;
      if (t->isPointerType())
        return t->getPointeeType().isConstQualified() && t->getPointeeType()->isArithmeticType();
      const CXXRecordDecl *r = record_of(t);
      if (!r || !r->hasDefinition() || r->isLambda())
        return false;
      if (is_view(r))
        return !is_mutable_span(t) &&
               slots_of(cast<ClassTemplateSpecializationDecl>(r)->getTemplateArgs()[0].getAsType()).empty();
      return !in_std(r) && !r->isUnion() && r->getNumBases() == 0 &&
             llvm::all_of(r->getDefinition()->fields(), [](const FieldDecl *f) {
               return !f->getType()->isReferenceType() && !f->isMutable() && only_reads(f->getType());
             });
    }

    // True when `t` is, or has among its template arguments, a pointer that allows writing. Strict code may hold
    // one but not follow it, so it must not hand one to code that would.
    auto holds_raw(QualType t) -> bool
    {
      t = t.getNonReferenceType().getCanonicalType();
      if (t->isPointerType())
        return !t->getPointeeType()->isFunctionType() &&
               (!t->getPointeeType().isConstQualified() || holds_raw(t->getPointeeType()));
      if (const auto *a = dyn_cast<ArrayType>(t.getTypePtr()))
        return holds_raw(a->getElementType());
      return llvm::any_of(type_args(record_of(t)), [](QualType x) { return holds_raw(x); });
    }

    // Where the borrows in a type come from, as lifetime names.
    struct Shape
    {
      std::string outer; // For a reference: the lifetime of what it refers to.
      std::map<std::string, std::set<std::string>> slots;
    };

    // Names the checker uses itself, or that would mean something else.
    auto reserved(const std::string &lifetime) -> bool
    {
      return lifetime == "self" || lifetime == "static";
    }

    auto is_name(StringRef s) -> bool
    {
      return !s.empty() && (llvm::isAlpha(s[0]) || s[0] == '_') &&
             llvm::all_of(s, [](char c) { return llvm::isAlnum(c) || c == '_'; });
    }

    // Peels AU_IN(...) and one layer of sugar at a time, so annotations inside typedefs are found too.
    auto peel(QualType &t) -> std::string
    {
      std::string name;
      while (true)
      {
        if (const auto *a = dyn_cast<AttributedType>(t.getTypePtr()))
        {
          const auto *attr = dyn_cast_or_null<AnnotateTypeAttr>(a->getAttr());
          if (attr && attr->getAnnotation() == "au::in" && attr->args_size() == 1 && name.empty())
            if (const auto *s = dyn_cast<StringLiteral>((*attr->args_begin())->IgnoreParenImpCasts()))
              name = is_name(s->getString()) ? s->getString().str() : "?" + s->getString().str();
          t = a->getModifiedType();
          continue;
        }
        if (isa<TemplateSpecializationType, TemplateTypeParmType, ReferenceType, PointerType>(t.getTypePtr()))
          return name;
        const QualType next = t->getLocallyUnqualifiedSingleStepDesugaredType();
        if (next.getTypePtr() == t.getTypePtr())
          return name;
        t = next;
      }
    }

    // True when AU_IN is written on `t`, or on what it refers to.
    auto is_annotated(QualType t) -> bool
    {
      if (!peel(t).empty())
        return true;
      const auto *ref = dyn_cast<ReferenceType>(t.getTypePtr());
      return ref && is_annotated(ref->getPointeeTypeAsWritten());
    }

    auto mutable_target(QualType t) -> bool
    {
      return t->isReferenceType() && !t->getPointeeType().isConstQualified();
    }

    // Reads the shape of `written`, the type in the source, whose instantiated form is `actual`.
    // `fallback` names what has no annotation. It is asked for "outer" and "slot".
    auto shape_of(QualType written, QualType actual, const std::function<std::string(const char *)> &fallback) -> Shape
    {
      Shape shape;
      std::string name = peel(written);
      if (actual->isReferenceType())
      {
        shape.outer = name.empty() ? fallback("outer") : name;
        actual = actual->getPointeeType();
        if (const auto *ref = dyn_cast<ReferenceType>(written.getTypePtr()))
        {
          written = ref->getPointeeTypeAsWritten();
          name = peel(written);
        }
        else
          name.clear();
      }

      const auto slots = slots_of(actual);
      if (slots.empty())
        return shape;

      if (const auto *param = dyn_cast<TemplateTypeParmType>(written.getTypePtr()); param && name.empty())
      {
        // Whatever T borrows, every other T in the signature borrows the same.
        const std::string t = param->getDecl() ? param_slot(param->getDecl()) : "<?>";
        for (const auto &s : slots)
          shape.slots[s] = {t};
        return shape;
      }

      std::map<std::string, std::set<std::string>> from_args;
      if (const auto *spec = dyn_cast<TemplateSpecializationType>(written.getTypePtr()))
        if (const CXXRecordDecl *r = record_of(actual); r && type_params(r))
        {
          const auto &args = cast<ClassTemplateSpecializationDecl>(r)->getTemplateArgs();
          const auto written_args = spec->template_arguments();
          for (unsigned i = 0; i < written_args.size() && i < args.size(); ++i)
            if (written_args[i].getKind() == TemplateArgument::Type && args[i].getKind() == TemplateArgument::Type)
            {
              const Shape inner = shape_of(written_args[i].getAsType(), args[i].getAsType(), fallback);
              for (const auto &[_, names] : inner.slots)
                from_args[param_slot(type_params(r)->getParam(i))].insert(names.begin(), names.end());
            }
        }

      for (const auto &s : slots)
        if (!name.empty())
          shape.slots[s] = {name};
        else if (from_args.count(s))
          shape.slots[s] = from_args[s];
        else
          shape.slots[s] = {fallback("slot")};
      return shape;
    }

    // Which lifetimes of `r` each slot of one of its base classes is. A lifetime of the base keeps its name. An empty
    // name stands for something that `r` does not say.
    auto shape_of_base(const CXXRecordDecl *r, const CXXBaseSpecifier &base)
        -> std::map<std::string, std::set<std::string>>
    {
      QualType written = base.getType();
      if (const CXXRecordDecl *p = pattern_of(r); p != r && p->hasDefinition())
      {
        p = p->getDefinition();
        const auto index = static_cast<unsigned>(&base - r->bases_begin());
        if (p->getNumBases() != r->getNumBases()) // `struct X : T...`
          written = {};
        else
          written = (p->bases_begin() + index)->getType();
      }
      std::map<std::string, std::set<std::string>> slots;
      if (!written.isNull())
        slots = shape_of(written, base.getType(), [](const char *) { return std::string(); }).slots;
      else
        for (const auto &s : slots_of(base.getType()))
          slots[s] = {""};
      const auto own = lifetimes_of(record_of(base.getType()));
      for (auto &[slot, names] : slots)
        if (names.count("") && llvm::is_contained(own, slot))
        {
          names.erase("");
          names.insert(slot);
        }
      return slots;
    }

    // ---- Signatures -------------------------------------------------------------------------------

    struct Signature
    {
      std::vector<Shape> params;
      Shape self; // For methods and constructors.
      Shape result;
      std::string problem;         // Not empty when the result needs an annotation it does not have.
      bool implied_static = false; // Nobody wrote that the result is valid for the whole program.
      bool implied_param = false;  // Nobody wrote that the result borrows the only parameter that can lend it.
      std::string needs;           // What it hands to other threads.

      // For comparing two declarations of one function.
      auto text() const -> std::string
      {
        std::string out;
        const auto put = [&](const Shape &s) {
          out += "(" + s.outer + ")";
          for (const auto &[slot, names] : s.slots)
          {
            out += slot + "=";
            for (const auto &n : names)
              out += n + ",";
          }
          out += ";";
        };
        for (const auto &p : params)
          put(p);
        put(result);
        return out + needs;
      }
    };

    // Whether there is a return statement in this one, not counting those of lambdas.
    auto returns_inside(const Stmt *s) -> bool
    {
      return s && (isa<ReturnStmt>(s) || (!isa<LambdaExpr>(s) && llvm::any_of(s->children(), returns_inside)));
    }

    // Where a result without an annotation borrows from.
    // `outer`: it is about what the result refers to, not about what that holds.
    auto result_from(Signature &sig, QualType result, const std::set<std::string> &borrowed, unsigned params,
                     const std::vector<QualType> &types, bool outer) -> std::string
    {
      if (params == 1 && borrowed.size() == 1)
      {
        sig.implied_param = true;
        return *borrowed.begin();
      }
      // What can be changed only comes from what can be changed, as in `ostream &operator<<(ostream &, const T &)`.
      if (outer && result->isLValueReferenceType() && mutable_target(result) &&
          llvm::all_of(sig.params, [](const Shape &p) { return p.slots.empty(); }))
      {
        const Shape *only = nullptr;
        unsigned changeable = 0;
        for (size_t i = 0; i < types.size(); ++i)
          if (types[i]->isReferenceType() && mutable_target(types[i]))
          {
            only = &sig.params[i];
            ++changeable;
          }
        if (changeable == 1)
          return only->outer;
      }
      // It can only be valid for the whole program. The body is held to this like to an annotation.
      if (borrowed.empty())
      {
        sig.implied_static = true;
        return "static";
      }
      // A view does not come from a number, as in `next_word(StringView line, usize &pos) -> StringView`.
      if (!result->isReferenceType() && !result->isPointerType())
      {
        std::set<std::string> likely;
        for (size_t i = 0; i < types.size() && i < sig.params.size(); ++i)
        {
          const QualType t = types[i].getNonReferenceType();
          if (types[i]->isReferenceType() && (t->isArithmeticType() || t->isEnumeralType()))
            continue;
          if (!sig.params[i].outer.empty())
            likely.insert(sig.params[i].outer);
          for (const auto &[_, names] : sig.params[i].slots)
            likely.insert(names.begin(), names.end());
        }
        if (likely.size() == 1)
          return *likely.begin();
      }
      sig.problem = "the result could borrow from more than one place. Say which with AU_IN";
      return "?";
    }

    // The signature behind a function pointer. A type has no annotations, so every parameter is on its own.
    auto signature_of(const FunctionProtoType *f) -> Signature
    {
      Signature sig;
      std::set<std::string> borrowed;
      unsigned borrowed_params = 0;
      for (unsigned i = 0; i < f->getNumParams(); ++i)
      {
        const std::string id = "#" + std::to_string(i + 1);
        const QualType t = f->getParamType(i).getCanonicalType();
        sig.params.push_back(shape_of(t, t, [&](const char *part) { return id + (*part == 'o' ? "&" : ""); }));
        const Shape &p = sig.params.back();
        if (!p.outer.empty())
          borrowed.insert(p.outer);
        for (const auto &[_, names] : p.slots)
          borrowed.insert(names.begin(), names.end());
        borrowed_params += !p.outer.empty() || !p.slots.empty();
      }
      const QualType r = f->getReturnType().getCanonicalType();
      std::vector<QualType> types;
      for (const QualType t : f->getParamTypes())
        types.push_back(t.getCanonicalType());
      sig.result = shape_of(
          r, r, [&](const char *part) { return result_from(sig, r, borrowed, borrowed_params, types, *part == 'o'); });
      return sig;
    }

    // A copy or move constructor or assignment that somebody wrote.
    auto copies_own_class(const FunctionDecl *f) -> bool
    {
      const auto *m = dyn_cast<CXXMethodDecl>(f);
      const auto *ctor = dyn_cast<CXXConstructorDecl>(f);
      return m && m->isUserProvided() &&
             (ctor ? ctor->isCopyOrMoveConstructor() : m->isCopyAssignmentOperator() || m->isMoveAssignmentOperator());
    }

    // `written` is the declaration to read, `actual` the function being called or checked.
    auto signature_of(const FunctionDecl *written, const FunctionDecl *actual) -> Signature
    {
      Signature sig;
      sig.needs = needs_of(actual).text() + (caller_promise(actual) ? "trusted;" : "") + terminated_text(actual);
      std::set<std::string> borrowed;
      unsigned borrowed_params = 0;
      for (unsigned i = 0; i < actual->getNumParams(); ++i)
      {
        const std::string id = "#" + std::to_string(i + 1);
        QualType w = actual->getParamDecl(i)->getType();
        if (const auto index = written_index(written, actual, i))
          w = written->getParamDecl(*index)->getType();
        // Every parameter that a pack turned into has the lifetime that was written once.
        if (const auto *pack = w->getAs<PackExpansionType>())
          w = is_annotated(pack->getPattern()) ? pack->getPattern() : actual->getParamDecl(i)->getType();
        sig.params.push_back(shape_of(w, actual->getParamDecl(i)->getType(),
                                      [&](const char *part) { return id + (*part == 'o' ? "&" : ""); }));
        // A copy borrows what the other object does, each lifetime for itself.
        if (i == 0 && copies_own_class(actual))
          for (auto &[slot, names] : sig.params[0].slots)
            if (names == std::set<std::string>{id})
              names = {slot};
        const Shape &p = sig.params.back();
        const auto before = borrowed.size();
        if (!p.outer.empty())
          borrowed.insert(p.outer);
        for (const auto &[_, names] : p.slots)
          borrowed.insert(names.begin(), names.end());
        borrowed_params += borrowed.size() != before || !p.outer.empty() || !p.slots.empty();
      }

      const auto *method = dyn_cast<CXXMethodDecl>(actual);
      const bool has_self = method && !method->isStatic();
      if (has_self)
      {
        sig.self.outer = "self";
        for (const auto &s : slots_of(method->getFunctionObjectParameterType()))
          sig.self.slots[s] = {s};
      }

      std::vector<QualType> types;
      for (const ParmVarDecl *p : actual->parameters())
        types.push_back(p->getType());
      sig.result = shape_of(written->getReturnType(), actual->getReturnType(), [&](const char *part) -> std::string {
        if (has_self)
          return "self";
        return result_from(sig, actual->getReturnType(), borrowed, borrowed_params, types, *part == 'o');
      });

      // A reference to an object of the same class, such as *this. What that borrows has the lifetimes of the class.
      if (const QualType r = actual->getReturnType(); has_self && (r->isReferenceType() || r->isPointerType()))
        if (actual->getASTContext().hasSameUnqualifiedType(r->getPointeeType(),
                                                           method->getFunctionObjectParameterType()))
          for (auto &[slot, names] : sig.result.slots)
            if (names == std::set<std::string>{"self"} && sig.self.slots.count(slot))
              names = {slot};

      // A result can only borrow from something that came in. Otherwise a misspelled name would mean "nothing".
      std::set<std::string> known = borrowed;
      known.insert({"static", "?", "<?>"});
      if (has_self)
      {
        known.insert("self");
        for (const auto &[slot, _] : sig.self.slots)
          known.insert(slot);
      }
      const auto look = [&](const std::string &n) {
        if (!n.empty() && !known.count(n) && sig.problem.empty() && n[0] != '<')
          sig.problem = "nothing that is passed in has the lifetime '" + n + "'";
      };
      look(sig.result.outer);
      for (const auto &[_, names] : sig.result.slots)
        for (const auto &n : names)
          look(n);
      const bool makes = isa<CXXConstructorDecl>(actual);
      const auto param_name = [&](const std::string &n) {
        if (n.size() > 1 && n[0] == '?')
          sig.problem = "'" + n.substr(1) + "' is not a name, so it cannot be a lifetime";
        else if (makes && n == "self")
          sig.problem = "a constructor cannot give out a borrow of the object it makes";
      };
      for (const Shape &p : sig.params)
      {
        param_name(p.outer);
        for (const auto &[_, names] : p.slots)
          for (const auto &n : names)
            param_name(n);
      }
      return sig;
    }

    // ---- What could be written --------------------------------------------------------------------

    // Collects places in files of the project. One that cannot be written to, such as in a macro, spoils it.
    struct Writer
    {
      Unit &unit;
      bool ok = true;

      auto put(std::vector<Insertion> &to, SourceLocation loc, std::string text, bool after = false) -> void
      {
        const auto &sm = unit.ctx.getSourceManager();
        if (loc.isInvalid() || loc.isMacroID() || !unit.is_checked(loc))
        {
          ok = false;
          return;
        }
        if (after)
          loc = Lexer::getLocForEndOfToken(loc, 0, sm, unit.ctx.getLangOpts());
        const auto [file, offset] = sm.getDecomposedLoc(loc);
        const auto entry = sm.getFileEntryRefForID(file);
        if (loc.isInvalid() || !entry)
          ok = false;
        else
          to.push_back({entry->getName().str(), offset, std::move(text)});
      }

      auto put_after(std::vector<Insertion> &to, SourceLocation type_end, const std::string &lifetime) -> void
      {
        if (type_end.isInvalid() || type_end.isMacroID())
        {
          ok = false;
          return;
        }
        const char last = *unit.ctx.getSourceManager().getCharacterData(type_end);
        put(to, type_end, (last == '&' || last == '*' ? "AU_IN(" : " AU_IN(") + lifetime + ")", true);
      }

      // AU_IN before the name of a parameter or field, or after its type if it has none.
      auto mark(std::vector<Insertion> &to, const DeclaratorDecl *d, const std::string &lifetime) -> void
      {
        const auto &sm = unit.ctx.getSourceManager();
        const TypeSourceInfo *info = d->getTypeSourceInfo();
        const SourceLocation end = info ? info->getTypeLoc().getEndLoc() : SourceLocation();
        const SourceLocation name = d->getIdentifier() ? d->getLocation() : SourceLocation();
        // In int (&x)[3], a part of the type follows the name.
        if (end.isInvalid() || (name.isValid() && !sm.isBeforeInTranslationUnit(end, name)))
          ok = false;
        else if (name.isValid())
          put(to, name, "AU_IN(" + lifetime + ") ");
        else
          put_after(to, end, lifetime);
      }

      auto mark_result(std::vector<Insertion> &to, const FunctionDecl *f, const std::string &lifetime) -> void
      {
        const FunctionTypeLoc type = f->getFunctionTypeLoc();
        const SourceLocation end = type ? type.getReturnLoc().getEndLoc() : SourceLocation();
        if (end.isInvalid() || end.isMacroID())
          ok = false;
        else if (type.getTypePtr()->castAs<FunctionProtoType>()->hasTrailingReturn())
          put_after(to, end, lifetime);
        else
          put(to, f->getQualifierLoc() ? f->getQualifierLoc().getBeginLoc() : f->getNameInfo().getBeginLoc(),
              "AU_IN(" + lifetime + ") ");
      }
    };

    // A lifetime can be written on it once, and then says all there is to say.
    auto is_single(const Shape &s) -> bool
    {
      return s.outer.empty() ? s.slots.size() == 1 : s.slots.empty();
    }

    // How the result of a function could say what it borrows from.
    auto offer_for(Unit &unit, const FunctionDecl *written, const FunctionDecl *actual, const Signature &sig)
        -> std::optional<Offer>
    {
      if (!is_single(sig.result) || written->getNumParams() != actual->getNumParams() ||
          is_annotated(written->getReturnType()))
        return std::nullopt;
      std::set<std::string> taken;
      for (const DeclContext *c = written->getDeclContext(); c; c = c->getParent())
        if (const auto *r = dyn_cast<CXXRecordDecl>(c))
          for (const std::string &name : lifetimes_of(r))
            taken.insert(name);
      Offer offer;
      for (char c = 'a'; c <= 'z' && offer.name.empty(); ++c)
        if (!taken.count(std::string(1, c)))
          offer.name = std::string(1, c);
      Writer w{unit};
      for (const FunctionDecl *f : written->redecls())
        w.mark_result(offer.always, f, offer.name);
      for (unsigned i = 0; i < written->getNumParams(); ++i)
      {
        const ParmVarDecl *p = written->getParamDecl(i);
        if (is_annotated(p->getType())) // Somebody has begun to write them, and knows more.
          return std::nullopt;
        if (!is_single(sig.params[i]) || p->isParameterPack())
          continue;
        std::vector<Insertion> places;
        for (const FunctionDecl *f : written->redecls())
          w.mark(places, f->getParamDecl(i), offer.name);
        offer.sources.emplace_back(p->getIdentifier() ? p->getNameAsString() : "#" + std::to_string(i + 1),
                                   std::move(places));
      }
      return w.ok && !offer.name.empty() ? std::optional(std::move(offer)) : std::nullopt;
    }

    // The same for a class that keeps a borrow in one field. What its constructors take could be the source.
    auto offer_for(Unit &unit, const CXXRecordDecl *r, const FieldDecl *field) -> std::optional<Offer>
    {
      if (const CXXRecordDecl *pattern = r->getTemplateInstantiationPattern())
        r = pattern;
      if (!lifetimes_of(r).empty() || r->getQualifierLoc() || !r->getIdentifier() ||
          isa<ClassTemplateSpecializationDecl>(r))
        return std::nullopt;
      const auto *written = cast<FieldDecl>(pattern_of(field));
      Offer offer;
      offer.name = "a";
      Writer w{unit};
      w.put(offer.always, r->getLocation(), "AU_LIFETIME(a) ");
      w.mark(offer.always, written, "a");
      for (const CXXConstructorDecl *c : r->ctors())
        if (!c->isImplicit() && !c->isDeleted() && !c->isCopyOrMoveConstructor())
          for (unsigned i = 0; i < c->getNumParams(); ++i)
          {
            const QualType t = c->getParamDecl(i)->getType();
            if (t->isDependentType() || is_annotated(t) ||
                !is_single(shape_of(t, t, [](const char *) { return std::string("?"); })))
              continue;
            std::vector<Insertion> places;
            for (const FunctionDecl *f : c->redecls())
              w.mark(places, f->getParamDecl(i), "a");
            offer.sources.emplace_back(c->getParamDecl(i)->getNameAsString(), std::move(places));
          }
      for (const CXXMethodDecl *m : r->methods())
      {
        const QualType t = m->getReturnType();
        if (m->isImplicit() || m->isStatic() || t->isDependentType() || is_annotated(t) ||
            !is_single(shape_of(t, t, [](const char *) { return std::string("?"); })))
          continue;
        std::vector<Insertion> places;
        Writer other{unit};
        for (const FunctionDecl *f : m->redecls())
          other.mark_result(places, f, "a");
        if (other.ok)
          offer.results.emplace_back(m->getQualifiedNameAsString(), std::move(places));
      }
      return w.ok ? std::optional(std::move(offer)) : std::nullopt;
    }

    // ---- State ------------------------------------------------------------------------------------

    struct Root
    {
      std::string name;
      QualType type; // Without the reference.
      bool is_ref = false;
      bool can_move = true;
      SourceLocation loc;
      std::map<const FieldDecl *, std::string> parts = {}; // For `auto [a, b]`: what its members are called.
    };

    // In `auto [a, b] = x`, there is one hidden variable, and `a` and `b` are its members. This says which, or gives
    // null for what is no plain member: an element of an array or a tuple, or what a class returns from its own get().
    auto bound_member(const BindingDecl *b) -> std::pair<const VarDecl *, const FieldDecl *>
    {
      const auto *v = dyn_cast_or_null<VarDecl>(b->getDecomposedDecl());
      if (!v || !b->getBinding())
        return {v, nullptr};
      if (!b->getHoldingVar())
      {
        const auto *m = dyn_cast<MemberExpr>(b->getBinding()->IgnoreParenImpCasts());
        const auto *base =
            m ? dyn_cast<DeclRefExpr>(m->getBase()->IgnoreParens()) : nullptr; // No cast: not from a base class.
        return {v, base && base->getDecl() == v ? dyn_cast<FieldDecl>(m->getMemberDecl()) : nullptr};
      }
      const CXXRecordDecl *r = record_of(v->getType().getNonReferenceType());
      if (r && std_name(r) == "pair")
        for (const auto &[name, part] :
             llvm::zip(std::array{"first", "second"}, cast<DecompositionDecl>(v)->bindings()))
          if (part == b)
            for (const FieldDecl *f : r->fields())
              if (f->getName() == name)
                return {v, f};
      return {v, nullptr};
    }

    // Part of a variable. For a reference variable, `deref` is always set: a reference is only ever used
    // for what it refers to.
    struct Place
    {
      const Root *root = nullptr;
      bool deref = false;
      std::vector<const FieldDecl *> path;

      auto operator<(const Place &o) const -> bool
      {
        return std::tie(root, deref, path) < std::tie(o.root, o.deref, o.path);
      }
    };

    // Whether this is a container with elements by number, for the advice in a message.
    auto is_sequence(const Place &p) -> bool
    {
      if (!p.root)
        return false;
      const CXXRecordDecl *r =
          record_of((p.path.empty() ? p.root->type : p.path.back()->getType()).getNonReferenceType());
      return r && llvm::is_contained({"vector", "array", "CompactVec", "TinyVec"}, r->getName());
    }

    auto overlaps(const Place &a, const Place &b) -> bool
    {
      if (a.root != b.root || a.deref != b.deref)
        return false;
      const auto n = std::min(a.path.size(), b.path.size());
      return std::equal(a.path.begin(), a.path.begin() + n, b.path.begin());
    }

    // True when `inner` is `outer` or a part of it.
    auto within_place(const Place &inner, const Place &outer) -> bool
    {
      return overlaps(inner, outer) && inner.path.size() >= outer.path.size();
    }

    // What a type has inside that matters for `never_self`.
    struct Insides
    {
      // Something that can be made to lead elsewhere. A reference cannot, but what it refers to can.
      bool leads = false;
      bool stores = false; // Something that this could lead to.
    };

    auto look_inside(QualType t, Insides &in) -> void
    {
      t = t.getCanonicalType();
      if (t->isReferenceType())
      {
        // What the lock of a guard protects is reached through a reference, and counts as a part of the guard.
        if (!slots_of(t).empty())
          in.leads = in.stores = true;
        return;
      }
      if (t->isArithmeticType() || t->isEnumeralType() || t->isNullPtrType())
        return;
      const CXXRecordDecl *r = record_of(t);
      if (is_mutable_span(t) || (r && is_view(r)))
      {
        in.leads = true;
        return;
      }
      if (!r || in_std(r) || r->isLambda() || !r->hasDefinition())
      {
        in.stores = true;
        in.leads |= !slots_of(t).empty();
        return;
      }
      for (const CXXBaseSpecifier &b : r->getDefinition()->bases())
        look_inside(b.getType(), in);
      for (const FieldDecl *f : r->getDefinition()->fields())
        look_inside(f->getType(), in);
    }

    // A view or pointer to plain numbers. std::nullopt if it is something else.
    auto leads_to_numbers(QualType t) -> std::optional<bool>
    {
      const CXXRecordDecl *r = record_of(t);
      if (t->isPointerType())
        return t->getPointeeType()->isArithmeticType();
      if (r && is_view(r))
        return cast<ClassTemplateSpecializationDecl>(r)->getTemplateArgs()[0].getAsType()->isArithmeticType();
      return std::nullopt;
    }

    // A class of the library with nothing but such views in it, and so with no number that one could refer to.
    auto only_leads_to_numbers(QualType t) -> bool
    {
      t = t.getCanonicalType();
      if (const auto numbers = leads_to_numbers(t))
        return *numbers;
      const CXXRecordDecl *r = record_of(t);
      if (!r || !in_std(r) || !is_modelled(r))
        return false;
      const auto inside = elements_of(r);
      return !inside.empty() && llvm::all_of(inside, only_leads_to_numbers);
    }

    // True for a type in which everything is a number, or a view or pointer to numbers. A pointer to `void` is not,
    // since it may lead to anything. A class can own more of itself, as a tree does, and is then no such type.
    auto only_numbers(QualType t, unsigned depth = 0) -> bool
    {
      const auto inside = [depth](QualType u) { return only_numbers(u, depth + 1); };
      if (depth > 32)
        return false;
      t = t.getCanonicalType();
      if (t->isArithmeticType() || t->isEnumeralType())
        return true;
      if (const auto *array = t->getAsArrayTypeUnsafe())
        return inside(array->getElementType());
      if (const auto numbers = leads_to_numbers(t))
        return *numbers;
      const CXXRecordDecl *r = record_of(t);
      if (!r || !r->hasDefinition() || r->isLambda())
        return false;
      if (in_std(r))
        return is_modelled(r) && llvm::all_of(elements_of(r), inside);
      r = r->getDefinition();
      return !r->isPolymorphic() &&
             llvm::all_of(r->bases(), [&](const CXXBaseSpecifier &b) { return inside(b.getType()); }) &&
             llvm::all_of(r->fields(), [&](const FieldDecl *f) { return inside(f->getType()); });
    }

    // True for a lambda without captures. Nothing is in it that a view of numbers could refer to.
    auto is_empty_lambda(QualType t) -> bool
    {
      const CXXRecordDecl *r = record_of(t.getNonReferenceType());
      return r && r->isLambda() && r->captures().empty();
    }

    // True for something that holds borrows, but can never lead to itself. A view or pointer to plain numbers is one,
    // so is a list of them, and so is an object whose views have nothing in it to refer to.
    auto never_self(QualType t) -> bool
    {
      t = t.getNonReferenceType().getCanonicalType();
      if (const auto numbers = leads_to_numbers(t))
        return *numbers;
      const CXXRecordDecl *r = record_of(t);
      if (r && in_std(r))
        return only_leads_to_numbers(t);
      if (!r || r->isLambda())
        return false;
      Insides in;
      look_inside(t, in);
      return !in.leads || !in.stores;
    }

    // Whether a borrow is an iterator, which is a position in a container.
    enum class Position
    {
      None,
      Some, // Any position, also the end.
      End,
    };

    struct Loan
    {
      Place place;
      bool mut;
      SourceLocation loc;

      // Held by a lambda that changes what it captured. Whoever holds the lambda can make that change by calling
      // it, even through a const reference. So such a lambda is always borrowed mutably, and never copied.
      bool captured = false;
      bool keeps = false; // The lambda may also leave there what it is called with.

      Position position = Position::None;
      bool kept = false; // Belongs to one iterator variable, and not to a result on its way there.

      // Of the elements that a span can change, and not of the span itself. They stay when the span goes, and whoever
      // holds this also holds what the span borrowed.
      bool elements = false;

      // The function that returned it, if it hardly comes from this argument, and nobody wrote where it does come from.
      const FunctionDecl *through = nullptr;
    };

    enum class EndedBy
    {
      Write,
      Read,
      MutableBorrow,
      SharedBorrow,
      Move,
      Death,
    };

    struct Ended
    {
      EndedBy how;
      SourceLocation loc;
      int call; // The call whose arguments ended it, or -1.
    };

    struct Value
    {
      Ids outer; // For a glvalue: the borrows it was reached through.
      Slots slots;
      bool full = false; // A unique_ptr or function pointer that is known not to be empty.
    };

    struct Moved
    {
      SourceLocation loc;
      bool last = false; // Only the last element of a vector was moved from, so that pop_back() removes the hole.
    };

    struct State
    {
      bool reachable = true;
      std::map<const Root *, Value> values;
      std::set<int> made; // The loans made on this path. Others cannot end on it.
      std::map<int, Ended> ended;
      std::map<Place, Moved> moved;
      std::set<Place> full; // Every unique_ptr and function pointer known not to be empty.
    };

    auto join(State &a, const State &b) -> void
    {
      if (!b.reachable)
        return;
      if (!a.reachable)
      {
        a = b;
        return;
      }
      for (const auto &[root, v] : b.values)
      {
        Value &to = a.values[root];
        add(to.outer, v.outer);
        for (const auto &[s, ids] : v.slots)
          add(to.slots[s], ids);
      }
      a.made.insert(b.made.begin(), b.made.end());
      a.ended.insert(b.ended.begin(), b.ended.end());
      for (const auto &[place, where] : b.moved)
        if (const auto [it, added] = a.moved.emplace(place, where); !added)
          it->second.last &= where.last;
      std::erase_if(a.full, [&](const Place &p) { return !b.full.count(p); });
    }

    // The result of an expression.
    struct Result
    {
      Value value;
      std::optional<Place> place; // Set when it names a known place.
      bool glvalue = false;

      // For a field of an AU_LIFETIME class: which slot of the class each slot of the field is.
      std::map<std::string, std::set<std::string>> field_slots;

      // Set for `v[i]` and the like. Looking an element up does not change the container, so the borrow
      // starts shared, and becomes mutable only if the element is then used mutably.
      std::optional<Place> upgrade;
      int upgrade_loan = -1;
      bool may_end_text = false;   // `s[i]` of a string, where i may be its size. Nobody may change that null.
      bool read_only = false;      // The container is const, even though the element's type is not.
      bool must_be_static = false; // A field that is AU_IN(static), or something in it.
      bool part = false;           // A base of what `place` names, so assigning to it does not replace the whole.
      const FieldDecl *promised = nullptr; // Set for a member that its class promises is never empty.
    };

    struct Access
    {
      Place place;
      bool write;
      SourceLocation loc;
      bool lent = false; // It was only given to a call that has not started yet, and that waits for all arguments.
    };

    struct Mentions;

    // What checking the body of a lambda found out.
    struct LambdaFacts
    {
      bool done = false;
      std::set<const ValueDecl *> written;
      bool self_written = false;
      std::set<unsigned> keeps_outer; // Parameters that something captured, or another parameter, may go on to borrow.
      std::set<unsigned> keeps_slots; // Parameters whose borrows are kept there.
      bool returns_own = true;        // Whether its result may borrow one of its own copies.
      // Whether its result is only good for as long as nobody calls or changes the lambda. If not, what the result may
      // refer to is only read, and lives outside.
      bool result_is_tied = true;
      bool keeps_own = true; // Whether a borrow of its own copies may be kept there, by a lambda that it calls.
      std::set<std::string> found;
      std::vector<Diagnostic>
          diagnostics; // Reported again at each use, because a loop throws away what its first rounds report.
      bool running = false;
    };

    struct Lambdas
    {
      std::map<const CXXRecordDecl *, const LambdaExpr *> written;
      std::map<const CXXMethodDecl *, LambdaFacts> facts;
    };

    // ---- The checker ------------------------------------------------------------------------------

    class Checker
    {
  public:
      auto run_constant(const Expr *init, QualType t, bool is_field) -> void;

      Checker(Unit &unit, const FunctionDecl *f, Lambdas &lambdas)
          : m_unit(unit), m_ctx(unit.ctx), m_f(f), m_all_lambdas(lambdas)
      {
      }

      auto run() -> void;

      auto check_field_type(QualType t, SourceLocation loc) -> bool
      {
        return check_type(t, loc);
      }

  private:
      Unit &m_unit;
      ASTContext &m_ctx;
      const FunctionDecl *m_f;
      Lambdas &m_all_lambdas;
      Signature m_sig;

      State m_state;
      std::vector<Loan> m_loans;
      std::vector<std::unique_ptr<Root>> m_roots;
      std::map<const ValueDecl *, const Root *> m_vars; // A binding is only here if a lambda captured it.
      const Root *m_this = nullptr;
      std::vector<std::vector<const Root *>> m_scopes;
      std::vector<const Root *> m_temporaries;
      std::map<std::string, int> m_regions;
      Ids m_lambda_regions;         // What a lambda passed in by the caller holds.
      Ids m_mutable_regions;        // What the caller lent to a span or an object that can change it.
      Ids m_keeping_regions;        // The same, for lambdas that keep what they are called with.
      const Root *m_kept = nullptr; // Stands for everything such lambdas can change.
      const VarDecl *m_declaring = nullptr;
      std::vector<std::string> m_region_names;
      std::vector<Access> m_log;
      bool m_lending = false;

      // A loop or a switch, which `break` and `continue` leave.
      struct Breaks
      {
        std::vector<State> states;
        size_t scopes; // How many scopes are open around it.
        bool loop = false;
        std::vector<State> continues;
        size_t body_scopes = 0; // How many scopes are open around a loop's body.
      };

      std::vector<Breaks *> m_breaks;

      std::set<const StmtExpr *> m_blocks;     // Those that can be checked where they are.
      std::set<const StmtExpr *> m_bad_blocks; // Those with something next to them that has to be destroyed.
      unsigned m_in_block = 0;                 // How many are being evaluated.

      // What a range-based for goes through, by the hidden iterator variable that Clang declares.
      struct Range
      {
        const Root *root;
        bool view; // Holds a copy of a view, instead of a borrow of a container.
        bool mut;
        const Root *over = nullptr; // For an iterator from someone's begin(): what it goes through.
      };

      std::map<const VarDecl *, Range> m_ranges;

      // Where the next expression to be evaluated may be an iterator.
      enum class Iterator
      {
        Refused,
        Alone,    // A statement of its own.
        Followed, // By a range-based for, which knows where to stop.
      };

      Iterator m_iterator = Iterator::Refused;
      Ids m_spared; // Iterators that the access under way leaves valid.
      // The last comparison with end(): the iterator, and the answer that means that it is somewhere else.
      std::optional<std::pair<const Expr *, std::pair<Place, bool>>> m_end_test;

      std::set<int> m_reported;

      // While checking the body of a lambda.
      const LambdaExpr *m_lambda = nullptr;
      std::vector<const Root *> m_captures;
      std::set<const Stmt *> m_visited; // Every expression that was evaluated.
      const Expr *m_alone = nullptr;    // A statement of its own, whose value nobody uses.
      const Expr *m_accessed = nullptr; // An element of an array that is read or written, not only named.
      const Expr *m_parsed = nullptr;   // A std::from_chars of which only `ec` is used.
      bool m_returns_own = false;       // The same for the result, if it is one of the lambda's own copies.
      Ids m_escaped;                    // What the body leaves in something that outlives the call.
      bool m_making = false;            // A constructor has not reached its body yet.
      bool m_unsettled = false;         // *this may have been moved from, so what its class promises may not hold.
      std::set<const Root *> m_written; // Every variable borrowed mutably or written, directly.
      int m_call = -1;
      int m_calls = 0;

      // ---- Reporting

      auto unsupported(const Stmt *s, const std::string &what) -> void
      {
        m_unit.error(s->getBeginLoc(), "unsupported",
                     what +
                         " cannot be checked, so Strict does not accept it. Use a trusted block, or another profile");
      }

      auto describe(const Place &p) -> std::string
      {
        std::string s = p.root->name;
        for (const auto *f : p.path)
          if (const auto part = p.root->parts.find(f); part != p.root->parts.end() && f == p.path.front())
            s = part->second;
          else
            s += "." + f->getNameAsString();
        return s;
      }

      auto region(const std::string &name) -> int
      {
        const auto [it, added] = m_regions.emplace(name, 0);
        if (added)
        {
          m_region_names.push_back(name);
          it->second = -static_cast<int>(m_region_names.size());
        }
        return it->second;
      }

      auto region_text(int id) -> std::string
      {
        const std::string &n = m_region_names[-id - 1];
        if (n == "<captures>")
          return "what this lambda captured";
        if (n == "<closure>")
          return "the lambda";
        if (n == "self")
          return "the object";
        if (n[0] != '#')
          return "lifetime '" + n + "'";
        const unsigned i = std::stoul(n.substr(1)) - 1;
        const std::string name = m_f->getParamDecl(i)->getNameAsString();
        return n.back() == '&' ? "parameter '" + name + "'" : "what parameter '" + name + "' borrows";
      }

      auto region_ids(const std::set<std::string> &names) -> Ids
      {
        Ids ids;
        for (const auto &n : names)
          if (n != "static" && !n.empty())
            ids.insert(region(n));
        return ids;
      }

      // What a result with these lifetimes may borrow. For an argument that holds something it can change, callers take
      // a borrow of it for one of that too. See bind() in check_call.
      auto allowed_ids(const std::set<std::string> &names) -> Ids
      {
        Ids ids = region_ids(names);
        const auto with = [&](const Shape &shape, QualType type) {
          if (!shape.outer.empty() && names.count(shape.outer) && holds_mutable(type))
            for (const auto &[_, held] : shape.slots)
              add(ids, region_ids(held));
        };
        if (const auto *method = dyn_cast<CXXMethodDecl>(m_f); method && m_this && !method->isStatic())
          with(m_sig.self, method->getFunctionObjectParameterType());
        for (unsigned i = 0; i < m_f->getNumParams(); ++i)
          if (m_f->getParamDecl(i)->getType()->isReferenceType())
            with(m_sig.params[i], m_f->getParamDecl(i)->getType());
        // Callers also count what a lambda gives, whatever the lifetimes say.
        for (unsigned i = 0; i < m_f->getNumParams(); ++i)
        {
          const QualType t = m_f->getParamDecl(i)->getType();
          const Borrowed gives = gives_borrow(t);
          const bool object_gives = called_gives_borrow(t);
          if (gives.any || object_gives)
            for (const auto &[_, held] : m_sig.params[i].slots)
              add(ids, region_ids(held));
          if (t->isReferenceType() && (gives.tied || object_gives))
            add(ids, region_ids({m_sig.params[i].outer}));
        }
        return ids;
      }

      // The error at the centre of it all: something is used after a borrow it holds has ended.
      auto alive(const Ids &ids, SourceLocation loc) -> void
      {
        for (const int id : ids)
        {
          const auto it = id >= 0 ? m_state.ended.find(id) : m_state.ended.end();
          if (it == m_state.ended.end() || !m_reported.insert(id).second)
            continue;
          const Loan &loan = m_loans[id];
          const Ended &end = it->second;
          const std::string what = "'" + describe(loan.place) + "'";
          std::vector<Note> notes = {m_unit.note(loan.loc, what + " is borrowed here")};
          if (loan.through && m_unit.origin_of(loan.through->getLocation()) == Origin::Project)
            notes.push_back(m_unit.note(loan.through->getLocation(),
                                        "nothing here says what the result of '" + loan.through->getNameAsString() +
                                            "' borrows, so it counts as a borrow of its argument. If it is valid for "
                                            "the whole program, such as a global, write AU_IN(static) on the result"));
          if (end.how == EndedBy::Death)
          {
            notes.push_back(m_unit.note(end.loc, what + " is gone after this"));
            m_unit.error(loc, "dangling-borrow", "this uses a borrow of " + what + ", which no longer exists", notes);
            continue;
          }
          if (end.call >= 0 && end.call == m_call)
          {
            m_unit.error(
                loc, "conflicting-borrow",
                what + " is passed twice to one call, and at least one of them can change it" +
                    (is_sequence(m_loans[id].place) ? ". For two different elements, Auxid has with_two_elements" : ""),
                notes);
            continue;
          }
          const char *how = "changed";
          if (end.how == EndedBy::Read)
            how = "read";
          else if (end.how == EndedBy::MutableBorrow)
            how = "borrowed mutably, and may have changed,";
          else if (end.how == EndedBy::SharedBorrow)
            how = "borrowed again";
          else if (end.how == EndedBy::Move)
            how = "moved from";
          notes.push_back(m_unit.note(end.loc, what + " is " + how + " here"));
          m_unit.error(loc, "invalidated-borrow",
                       "this uses a borrow of " + what + " that ended when " + what + " was " + how + " in between",
                       notes);
        }
      }

      // A part of what a parameter `const T &AU_IN(static)` refers to. What it borrows itself has loans of its own.
      auto is_static_loan(int id) const -> bool
      {
        if (id < 0)
          return false;
        const Loan &loan = m_loans[id];
        if (loan.mut || loan.captured || loan.elements || loan.position != Position::None || !loan.place.deref)
          return false;
        for (unsigned i = 0; i < m_f->getNumParams(); ++i)
          if (const auto it = m_vars.find(m_f->getParamDecl(i)); it != m_vars.end() && it->second == loan.place.root)
            return loan.place.root->is_ref && !mutable_target(m_f->getParamDecl(i)->getType()) &&
                   m_sig.params[i].outer == "static";
        return false;
      }

      // Nothing else that is borrowed here is valid for the whole program: what is has no borrow at all.
      auto only_static(const Ids &ids, const std::string &what, SourceLocation loc) -> void
      {
        if (!llvm::all_of(ids, [&](int id) { return is_static_loan(id); }))
          m_unit.error(loc, "lifetime-mismatch", what + " has to be valid for the whole program, and this is not");
      }

      auto alive(const Value &v, SourceLocation loc) -> void
      {
        alive(v.outer, loc);
        for (const auto &[_, ids] : v.slots)
          alive(ids, loc);
      }

      // ---- Places

      auto new_root(std::string name, QualType type, bool is_ref, SourceLocation loc) -> Root *
      {
        m_roots.push_back(
            std::make_unique<Root>(Root{std::move(name), type.getNonReferenceType(), is_ref, !is_ref, loc}));
        return m_roots.back().get();
      }

      auto same_type(QualType a, QualType b) -> bool
      {
        return m_ctx.hasSameUnqualifiedType(a.getNonReferenceType(), b.getNonReferenceType());
      }

      // Converts slots between types. When the types differ, every slot gets everything.
      auto fit(const Slots &from, QualType from_type, QualType to_type) -> Slots
      {
        Slots to;
        const bool same = same_type(from_type, to_type);
        const Ids all = all_of(from);
        for (const auto &s : slots_of(to_type))
          to[s] = same && from.count(s) ? from.at(s) : all;
        return to;
      }

      // What a variable holds. For a reference, that includes what is held by everything it may refer to.
      auto contents(const Root *root) -> Slots
      {
        Slots slots = m_state.values[root].slots;
        if (root->is_ref)
          for (const int id : m_state.values[root].outer)
            if (id >= 0 && m_loans[id].place.root != root)
              for (const auto &[s, ids] :
                   fit(contents(m_loans[id].place.root), m_loans[id].place.root->type, root->type))
                add(slots[s], ids);
        return slots;
      }

      // Whether this is a borrow of `root` and nothing else, also through a reference to it.
      auto only_of(int id, const Root *root, int steps = 8) -> bool
      {
        if (id < 0 || steps == 0 || m_loans[id].elements)
          return false;
        const Root *from = m_loans[id].place.root;
        if (from == root)
          return true;
        const Ids &outer = m_state.values[from].outer;
        return from->is_ref && !outer.empty() &&
               llvm::all_of(outer, [&](int next) { return only_of(next, root, steps - 1); });
      }

      auto store(const Root *root, const Slots &slots, QualType type) -> void
      {
        // A guard of a map of numbers, say, cannot go on to hold a borrow of that map.
        for (const auto &[s, ids] : fit(slots, type, root->type))
          for (const int id : ids)
            if (!only_of(id, root) || !never_self(root->type))
              m_state.values[root].slots[s].insert(id);
        if (root->is_ref)
          store_through(m_state.values[root].outer, slots, type, root);
      }

      auto store_through(const Ids &outer, const Slots &slots, QualType type, const Root *from) -> void
      {
        for (const int id : outer)
          if (id >= 0 && m_loans[id].place.root != from)
            store(m_loans[id].place.root, slots, type);
      }

      auto end_loans(const Place &p, bool write, EndedBy how, SourceLocation loc, int except = -1) -> void
      {
        for (const int i : m_state.made)
          if (i != except && (write || m_loans[i].mut) && overlaps(p, m_loans[i].place) && !m_spared.count(i))
            m_state.ended.emplace(i, Ended{how, loc, m_call});
      }

      auto access(const Place &p, bool write, EndedBy how, SourceLocation loc, bool log = true, int except = -1) -> void
      {
        for (const auto &[moved, where] : m_state.moved)
          if (overlaps(p, moved))
          {
            m_unit.error(loc, "use-after-move", "'" + describe(moved) + "' is used after it was moved from",
                         {m_unit.note(where.loc, "it is moved from here")});
            m_state.moved.erase(moved);
            break;
          }
          else if (moved.root != p.root && moved.deref && lent_from(moved.root, p))
          {
            // Moved from through a reference, as in `auto &x = v[0]`, and x has no new value yet.
            m_unit.error(loc, "use-after-move",
                         "'" + describe(p) + "' is used after '" + describe(moved) +
                             "', which is a part of it, was moved from",
                         {m_unit.note(where.loc, "it is moved from here")});
            m_state.moved.erase(moved);
            break;
          }
        if (write)
        {
          m_written.insert(p.root);
          std::erase_if(m_state.full, [&](const Place &f) { return overlaps(f, p); });
        }
        if (p.deref)
          alive(m_state.values[p.root].outer, loc);
        end_loans(p, write, how, loc, except);
        if (log)
          log_access(p, write, loc);
      }

      // For the unsequenced check, an access through a reference is also an access to what it refers to.
      auto log_access(const Place &p, bool write, SourceLocation loc) -> void
      {
        m_log.push_back({p, write, loc, m_lending});
        if (p.deref)
          log_through(m_state.values[p.root].outer, write, loc, p.root);
      }

      auto log_through(const Ids &outer, bool write, SourceLocation loc, const Root *from) -> void
      {
        for (const int id : outer)
          if (id >= 0 && m_loans[id].place.root != from)
            log_access(m_loans[id].place, write, loc);
      }

      auto lend(const Place &p, bool mut, SourceLocation loc, bool elements = false) -> int
      {
        m_loans.push_back({p, mut, loc});
        const int id = static_cast<int>(m_loans.size()) - 1;
        m_loans[id].elements = elements;
        m_state.made.insert(id);
        return id;
      }

      // Turns the shared borrow behind `v[i]` into a mutable one.
      auto make_mutable(Result &r, SourceLocation loc) -> void
      {
        if (r.read_only)
          m_unit.error(loc, "mutable-from-shared",
                       "this changes something reached through a const object or a shared borrow");
        if (std::exchange(r.may_end_text, false))
          m_unit.error(loc, "string-end",
                       "the index may be the size of the string, and the library lets this change the null that ends "
                       "it. Write s.at(i) = c, which stops there");
        if (!r.upgrade)
          return;
        alive(r.value.outer, loc); // The arguments of a call may have ended it since it was looked up.
        const bool full = m_state.full.count(*r.upgrade) != 0;
        const Ids spared = std::exchange(m_spared, positions_in(*r.upgrade)); // Only an element changes.
        access(*r.upgrade, true, EndedBy::MutableBorrow, loc, false, r.upgrade_loan);
        m_spared = spared;
        if (full) // Changing what a unique_ptr owns does not make it empty.
          m_state.full.insert(*r.upgrade);
        r.value.outer.erase(r.upgrade_loan);
        m_state.ended.emplace(r.upgrade_loan, Ended{EndedBy::MutableBorrow, loc, m_call});
        r.value.outer.insert(lend(*r.upgrade, true, loc, r.upgrade_loan >= 0 && m_loans[r.upgrade_loan].elements));
        r.upgrade.reset();
      }

      // True when `ids` includes what a lambda needs to change something. In a template, the lambda came from
      // the caller, and may be such a one.
      auto can_change(const Ids &ids) -> bool
      {
        return std::any_of(ids.begin(), ids.end(), [&](int id) {
          return id >= 0 ? m_loans[id].captured : m_lambda_regions.count(id) + m_mutable_regions.count(id) != 0;
        });
      }

      // Copying such a lambda would give two ways to make the change.
      auto forbid_copy(const Expr *e, const Slots &slots) -> void
      {
        const Expr *from = e->IgnoreParens();
        while (const auto *c = dyn_cast<ImplicitCastExpr>(from))
          from = c->getSubExpr()->IgnoreParens();
        if (isa<MaterializeTemporaryExpr>(from)) // Nothing is left of the original.
          return;
        if (e->isLValue())
          forbid_copies(e, slots);
      }

      // The same for a library function that makes any number of copies of `e`.
      auto forbid_copies(const Expr *e, const Slots &slots) -> void
      {
        if (only_reads(e->getType()))
          return;
        if (can_change(all_of(slots)) || holds_mutable(e->getType()))
          m_unit.error(
              e->getExprLoc(), "copied-lambda",
              "this copies something that can change what it borrows, such as a lambda, a span, or an object with a "
              "span or a reference that is not const. Move it, or pass "
              "a reference");
      }

      // From here on, these borrows are held by something that can change what they lead to, wherever it goes.
      auto mark_mutable(const Ids &ids) -> void
      {
        for (const int id : ids)
          if (id < 0)
            m_mutable_regions.insert(id);
          else
            m_loans[id].captured = true;
      }

      // What a span leads to. If it is a member of something that was lent, that ends before anything the object
      // borrows, and the borrow of the object says the rest.
      static auto leads_to(const Result &r) -> Ids
      {
        Ids ids = all_of(r.value.slots);
        if (r.place && r.place->deref && !r.place->path.empty())
          std::erase_if(ids, [](int id) { return id < 0; });
        return ids;
      }

      // Copying a span that can change what it refers to borrows the original until the copy is gone.
      auto reborrow(Result &r, bool mut, SourceLocation loc) -> Ids
      {
        const Ids inside = leads_to(r);
        Ids ids = borrow(r, mut, loc, true, r.place && is_mutable_span(type_at(*r.place)));
        add(ids, inside);
        mark_mutable(ids);
        return ids;
      }

      // `exact`: a shared borrow stays shared, because what is done with it is known.
      auto borrow(Result &r, bool mut, SourceLocation loc, bool exact = false, bool elements = false) -> Ids
      {
        if (mut && r.must_be_static)
          m_unit.error(loc, "unsupported", "a mutable borrow of something that must stay AU_IN(static)");
        if (mut && r.promised)
          m_unit.error(loc, "maybe-empty",
                       "an AU_INVARIANT says that '" + r.promised->getNameAsString() +
                           "' is never empty, and this could empty it. Only assign a new value that is not empty");
        need_settled(r, loc);
        const llvm::SaveAndRestore lending(m_lending, true);
        if (mut)
          make_mutable(r, loc);
        else
          mut = !exact && can_change(all_of(r.value.slots)) && !(r.place && respects_const(type_at(*r.place)));
        if (!r.place)
        {
          alive(r.value.outer, loc);
          log_through(r.value.outer, mut, loc, nullptr);
          return r.value.outer;
        }
        const bool keeps = m_unsettled && r.place->root == m_this && r.place->path.empty() && settled();
        access(*r.place, mut, mut ? EndedBy::MutableBorrow : EndedBy::SharedBorrow, loc);
        if (keeps) // Whoever gets the object keeps what its class promises.
          for (const FieldDecl *f : promises_of(record_of(m_this->type)))
            m_state.full.insert(Place{m_this, true, {f}});
        Ids ids = r.value.outer;
        ids.insert(lend(*r.place, mut, loc, elements));
        return ids;
      }

      // True when every member of *this that is promised not to be empty has a value for sure.
      auto settled() -> bool
      {
        const CXXRecordDecl *r = record_of(m_this->type);
        const auto promised = promises_of(r);
        return llvm::all_of(promised,
                            [&](const FieldDecl *f) { return m_state.full.count(Place{m_this, true, {f}}); }) &&
               llvm::none_of(r->getDefinition()->fields(),
                             [](const FieldDecl *f) { return holds_promise(f->getType()); }) &&
               llvm::none_of(r->getDefinition()->bases(),
                             [](const CXXBaseSpecifier &b) { return holds_promise(b.getType()); });
      }

      auto unsettled(SourceLocation loc) -> void
      {
        m_unsettled = false; // Once is enough.
        m_unit.error(loc, "maybe-empty",
                     isa<CXXDestructorDecl>(m_f)
                         ? "a destructor also runs after the object was moved from, and then an AU_INVARIANT that says "
                           "a member is not empty does not hold. Check the member itself here"
                         : "this operator can be called on an object that was moved from, and it has to give every "
                           "member that an AU_INVARIANT says is not empty a new value first. Use = default if you can");
      }

      // A destructor or an operator= may run on an object that was moved from. Others would rely on its promises.
      auto need_settled(const Result &r, SourceLocation loc) -> void
      {
        if (m_unsettled && r.place && r.place->root == m_this && holds_promise(type_at(*r.place)) &&
            !(r.place->path.empty() && settled()))
          unsettled(loc);
      }

      auto known_full(const Result &r) const -> bool
      {
        return r.value.full || (r.place && m_state.full.count(*r.place));
      }

      // Reads the value of an expression.
      auto load(Result r, SourceLocation loc) -> Value
      {
        need_settled(r, loc);
        if (r.place)
        {
          access(*r.place, false, EndedBy::Read, loc);
          alive(r.value.outer, loc);
        }
        else if (r.glvalue)
        {
          alive(r.value.outer, loc);
          log_through(r.value.outer, false, loc, nullptr);
        }
        for (const auto &[_, ids] : r.value.slots)
          alive(ids, loc);
        const bool full = known_full(r);
        return {{}, std::move(r.value.slots), full};
      }

      // `held` is the type that is assigned to, when destroying its old value could run code.
      auto assign(Result &r, const Value &v, QualType type, SourceLocation loc, QualType held = {}) -> void
      {
        if (r.must_be_static)
          only_static(all_of(v.slots), "this field", loc);
        if (r.promised && !v.full)
          m_unit.error(loc, "maybe-empty",
                       "an AU_INVARIANT says that '" + r.promised->getNameAsString() +
                           "' is never empty, and this value may be. Check it first");
        if (!held.isNull() && drop_uses(held) && !(r.place && m_state.moved.count(*r.place) && moved_out(held)))
          alive(all_of(r.value.slots), loc);
        make_mutable(r, loc);
        if (!r.place)
        {
          alive(r.value.outer, loc);
          log_through(r.value.outer, true, loc, nullptr);
          store_through(r.value.outer, v.slots, type, nullptr);
          return;
        }
        alive(r.value.outer, loc);
        const Root *root = r.place->root;
        const bool whole = !root->is_ref && r.place->path.empty() && !r.part;
        if (!r.part) // A new value makes what was moved from whole again.
          std::erase_if(m_state.moved, [&](const auto &m) { return within_place(m.first, *r.place); });
        access(*r.place, true, EndedBy::Write, loc);
        if (whole && assigns_whole(root->type))
          m_state.values[root].slots = fit(v.slots, type, root->type);
        else if (r.field_slots.empty())
          store(root, v.slots, type);
        else
          store_field(root, r.field_slots, v.slots);
        if (v.full && !r.part)
          m_state.full.insert(*r.place);
      }

      // Stores into a field, given which slot of its class each slot of the field is.
      auto store_field(const Root *root, const std::map<std::string, std::set<std::string>> &field, const Slots &slots)
          -> void
      {
        const Ids all = all_of(slots);
        Slots named;
        for (const auto &s : slots_of(root->type))
          named[s];
        for (const auto &[s, names] : field)
          for (const auto &n : names)
            add(named[n], slots.count(s) ? slots.at(s) : all);
        store(root, named, root->type);
      }

      // True when a reference may lead to something in `p`.
      auto lent_from(const Root *ref, const Place &p) -> bool
      {
        const Ids &outer = m_state.values[ref].outer;
        return llvm::any_of(outer, [&](int id) { return id >= 0 && overlaps(m_loans[id].place, p); });
      }

      // True when what `p` names belongs to someone else, and the variable only has a reference to it.
      static auto is_elsewhere(const Place &p) -> bool
      {
        return llvm::any_of(p.path, [](const FieldDecl *f) { return f->getType()->isReferenceType(); });
      }

      static auto type_at(const Place &p) -> QualType
      {
        return p.path.empty() ? p.root->type : p.path.back()->getType();
      }

      // At the end of a reference that was moved from, the hole is in what it referred to. That may be about to be
      // destroyed or cleared, which is fine. False if it is not known what that is.
      auto pass_hole_on(const Root *ref) -> bool
      {
        SourceLocation where;
        for (const auto &[place, moved] : m_state.moved)
          if (place.root == ref)
            where = moved.loc;
        if (where.isInvalid())
          return true;
        std::vector<Place> owners;
        Ids unknown; // What the caller lent. Fine if it is only the way to one of the owners.
        for (const int id : m_state.values[ref].outer)
        {
          if (id < 0)
          {
            unknown.insert(id);
            continue;
          }
          const Place &p = m_loans[id].place;
          if (llvm::any_of(m_ranges, [&](const auto &r) { return r.second.root == p.root; }))
            continue; // The hidden variable of a range-based for. The range itself is in the list too.
          const CXXRecordDecl *r = record_of(type_at(p));
          if (m_loans[id].captured || is_elsewhere(p) || !slots_of(type_at(p)).empty() ||
              (r && (is_view(r) || r->isLambda())))
            return false; // It may only lead to the hole.
          owners.push_back(p);
        }
        for (const Place &p : owners)
          if (p.deref)
            for (const int id : m_state.values[p.root].outer)
              unknown.erase(id);
        if (!unknown.empty())
          return false;
        for (const Place &p : owners)
          m_state.moved[p] = {where};
        std::erase_if(m_state.moved, [&](const auto &m) { return m.first.root == ref; });
        return !owners.empty();
      }

      // What was moved from behind a borrow needs a new value before the borrow ends.
      auto whole_again(const Root *root, SourceLocation loc) -> void
      {
        for (const auto &[place, where] : m_state.moved)
          if (place.root == root)
          {
            m_unit.error(loc, "move-from-borrow",
                         "'" + describe(place) +
                             "' was moved from and did not get a new value. This leaves a hole in "
                             "something that is owned elsewhere",
                         {m_unit.note(where.loc, "it is moved from here")});
            break;
          }
        std::erase_if(m_state.moved, [&](const auto &m) { return m.first.root == root; });
      }

      auto die(const Root *root, SourceLocation loc) -> void
      {
        const Place place{root, false, {}};
        if (root->is_ref && !root->can_move && (m_lambda || !pass_hole_on(root)))
          whole_again(root, loc);
        if (!root->is_ref && !(m_state.moved.count(place) && moved_out(root->type)) && drop_uses(root->type))
          alive(Value{{}, m_state.values[root].slots}, loc);
        const Ids spared = m_spared;
        if (is_mutable_span(root->type))
          for (const int i : m_state.made)
            if (m_loans[i].elements && m_loans[i].place.root == root && m_loans[i].place.path.empty())
              m_spared.insert(i);
        end_loans(place, true, EndedBy::Death, loc);
        m_spared = spared;
        std::erase_if(m_state.moved, [&](const auto &m) { return within_place(m.first, place); });
        std::erase_if(m_state.full, [&](const Place &f) { return f.root == root; });
      }

      // What calling a lambda, now or behind a call that takes it, may leave in what it captured.
      auto flow(const Ids &lambda, const Ids &given, bool from_outside) -> void
      {
        for (const int id : lambda)
        {
          if (id < 0)
          {
            if (from_outside ? m_keeping_regions.count(id) : m_lambda_regions.count(id))
              add(m_state.values[m_kept].slots[""], given);
            continue;
          }
          if (!m_loans[id].captured || m_loans[id].elements || (from_outside && !m_loans[id].keeps))
            continue;
          // The lambda's own borrow of a string_view, say, is not something that string_view can go on to hold.
          Ids kept = given;
          if (m_loans[id].place.path.empty() && never_self(m_loans[id].place.root->type))
            std::erase_if(kept,
                          [&](int other) { return other >= 0 && m_loans[other].place.root == m_loans[id].place.root; });
          store_through({id}, {{"", kept}}, m_ctx.VoidPtrTy, nullptr);
        }
      }

      // A result with views of numbers does not borrow a lambda that has nothing in it.
      auto forget_empty_lambdas(Result &r, QualType type) -> void
      {
        if (r.glvalue || !only_numbers(type))
          return;
        for (auto &[_, ids] : r.value.slots)
          std::erase_if(ids, [&](int id) {
            return id >= 0 && m_loans[id].place.path.empty() && is_empty_lambda(m_loans[id].place.root->type);
          });
      }

      // A lambda made by a call holds borrows like one made here.
      auto returns_lambda(QualType t, const Result &r) -> void
      {
        if (!holds_lambda(t) && !holds_mutable(t))
          return;
        const bool keeping = keeps(t);
        Ids ids = r.value.outer;
        add(ids, all_of(r.value.slots));
        for (const int id : ids)
          if (id >= 0 && m_loans[id].mut)
          {
            m_loans[id].captured = true;
            m_loans[id].keeps |= keeping;
          }
      }

      auto end_temporaries(size_t from, SourceLocation loc) -> void
      {
        while (m_temporaries.size() > from)
        {
          die(m_temporaries.back(), loc);
          m_temporaries.pop_back();
        }
      }

      // ---- Types

      auto check_type(QualType t, SourceLocation loc, bool top = true) -> bool;
      auto check_deleter(QualType t, SourceLocation loc) -> bool;

      // ---- Expressions

      auto eval(const Expr *e) -> Result;
      auto eval_block(const StmtExpr *e) -> Result;
      auto eval_cast(const CastExpr *e) -> Result;
      auto eval_unary(const UnaryOperator *e) -> Result;
      auto eval_binary(const BinaryOperator *e) -> Result;
      auto eval_member(const MemberExpr *e) -> Result;
      auto eval_field(Result r, const FieldDecl *field, const Expr *at, bool constant) -> Result;
      auto eval_construct(const CXXConstructExpr *e) -> Result;
      auto take_span(const Expr *e) -> Result;
      auto known_order(QualType t, bool hashed) -> bool;
      auto check_table_call(const CXXRecordDecl *r, const std::string &name, ArrayRef<const Expr *> args,
                            const Expr *at) -> bool;
      auto global_value(const VarDecl *v, SourceLocation loc) -> Result;
      auto taken_by(const CXXRecordDecl *r, ArrayRef<const Expr *> args, std::vector<Result> &values) -> Ids;
      auto eval_init_list(const InitListExpr *e) -> Result;
      auto eval_operator(const CXXOperatorCallExpr *e) -> Result;
      auto eval_move(const Expr *arg, SourceLocation loc) -> Result;
      auto eval_lambda(const LambdaExpr *e) -> Result;
      auto call_lambda(const CXXMethodDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                       const Expr *at) -> Result;
      auto run_lambda(const LambdaExpr *e) -> void;
      auto check_skipped() -> void;
      auto facts(const CXXMethodDecl *op) -> const LambdaFacts &;
      auto check_later(const FunctionDecl *f, ArrayRef<const Expr *> args, SourceLocation loc) -> void;
      auto keeps(QualType t) -> bool;

      struct Borrowed
      {
        bool any = false;
        bool tied = false; // See LambdaFacts::result_is_tied.
        bool own = false;  // It may be of the lambda's own copies.
      };

      auto gives_borrow(QualType t) -> Borrowed;
      auto called_gives_borrow(QualType t) -> bool;
      auto use_lambda_type(QualType t) -> void;
      auto note_lambdas(QualType t, const Ids &ids) -> void;
      auto handed(QualType to, ArrayRef<const Expr *> args, SourceLocation loc) -> void;
      auto made_in_place(const FunctionDecl *f, QualType to, ArrayRef<const Expr *> args, const Expr *at) -> void;
      auto calls_for_each(const Expr *e, QualType element, unsigned count, bool tests = true) -> std::string;
      auto erase_if(ArrayRef<const Expr *> args, const Expr *at, Result out) -> Result;
      auto eval_from_chars(ArrayRef<const Expr *> args, const Expr *at, Result out) -> Result;
      auto check_before_ready(const Expr *e, const std::set<const FieldDecl *> &ready) -> void;
      auto check_abstract_this(const Stmt *s) -> void;
      auto check_ignored(const Expr *e) -> void;
      auto declare_params() -> bool;
      auto eval_object(const Expr *e, bool arrow) -> Result;
      auto hidden_rule(const FunctionDecl *f, const Expr *object, ArrayRef<const Expr *> args, const Expr *at)
          -> std::string;
      auto eval_library(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                        const Expr *at) -> Result;
      auto eval_stream(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                       const Expr *at, Result out) -> Result;
      auto eval_std(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args, const Expr *at)
          -> Result;
      auto eval_call(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args, const Expr *at)
          -> Result;
      auto eval_args(ArrayRef<const Expr *> exprs, std::vector<Result> &out) -> void;

      auto eval_function(const FunctionDecl *f, const Expr *at) -> Result;
      auto call_pointer(const CallExpr *e) -> Result;
      auto pass(const Signature &sig, const std::vector<QualType> &types, QualType result, const CXXMethodDecl *method,
                const Expr *object, bool arrow, ArrayRef<const Expr *> args, const Expr *at, Result out) -> Result;
      auto address_of(const Expr *e, SourceLocation loc) -> Result;
      auto eval_subscript(const ArraySubscriptExpr *e) -> Result;
      auto forbid_strings(ArrayRef<const Expr *> args, SourceLocation loc) -> void;

      // Code whose signature Strict can rely on.
      auto relied_on(const FunctionDecl *f) -> bool
      {
        const FunctionDecl *def = nullptr;
        f->isDefined(def);
        const auto good = [&](const FunctionDecl *d) {
          const Profile p = m_unit.profile_of(d);
          return p == Profile::Strict || p == Profile::Trusted;
        };
        if (trusted_reason(f))
          return true;
        // Where a C function or a compiler builtin is defined, nothing was checked.
        if (!def && (f->isExternC() || f->getBuiltinID() != 0))
          return m_unit.profile_of(f) == Profile::Trusted && f->getBuiltinID() == 0;
        return good(f) && (!def || good(def));
      }

      // True when somebody vouches for a function: it is Trusted, or all it does is one trusted statement.
      auto vouched(const FunctionDecl *f, bool whole) -> bool
      {
        const FunctionDecl *def = nullptr;
        if (!f->isDefined(def))
          pattern_of(f)->isDefined(def); // A template that this file never needed.
        if (trusted_reason(f) || m_unit.profile_of(def ? def : f) == Profile::Trusted)
          return true;
        const auto *body = def ? dyn_cast_or_null<CompoundStmt>(pattern_of(def)->getBody()) : nullptr;
        if (!body && def)
          body = dyn_cast_or_null<CompoundStmt>(def->getBody());
        if (!body || (whole && body->size() != 1))
          return false;
        const std::function<bool(const Stmt *)> says = [&](const Stmt *s) {
          if (!s || isa<Expr>(s))
            return false;
          const auto *a = dyn_cast<AttributedStmt>(s);
          return (a && reason_in(a->getAttrs(), m_ctx.getSourceManager())) ||
                 (!whole && llvm::any_of(s->children(), says));
        };
        return llvm::any_of(body->body(), says);
      }

      // Whether what an operator-> returns can be followed: a pointer into the object that is never null, and that
      // only allows writing if the object does. So every `return` gives an address, or is trusted.
      auto follows(const FunctionDecl *f) -> bool
      {
        const auto *method = dyn_cast<CXXMethodDecl>(f);
        const auto *to = f->getReturnType()->getAs<PointerType>();
        const auto *written = pattern_of(f)->getReturnType()->getAs<PointerType>();
        if (QualType t = pattern_of(f)->getReturnType(); !method || !to || !written || !peel(t).empty())
          return false;
        if (!to->getPointeeType()->isObjectType() || (method->isConst() && !to->getPointeeType().isConstQualified()))
          return false;
        if (trusted_reason(f))
          return true;
        const FunctionDecl *def = nullptr;
        if (!f->isDefined(def))
          return false;
        if (m_unit.profile_of(def) == Profile::Trusted)
          return true;
        const std::function<bool(const Stmt *)> good = [&](const Stmt *s) {
          if (!s || isa<LambdaExpr>(s))
            return true;
          if (const auto *a = dyn_cast<AttributedStmt>(s); a && reason_in(a->getAttrs(), m_ctx.getSourceManager()))
            return true;
          if (const auto *r = dyn_cast<ReturnStmt>(s))
          {
            const auto *u =
                r->getRetValue() ? dyn_cast<UnaryOperator>(r->getRetValue()->IgnoreParenImpCasts()) : nullptr;
            return u && u->getOpcode() == UO_AddrOf;
          }
          return llvm::all_of(s->children(), good);
        };
        return good(def->getBody());
      }

      // `*this`, as a place.
      auto this_object() -> Result
      {
        Result r;
        r.place = Place{m_this, true, {}};
        r.glvalue = true;
        r.value = m_state.values[m_this];
        return r;
      }

      // A borrow of what an assignment reads from, which has to last until the assignment is done.
      auto hold(Result &r, const Expr *e) -> Ids
      {
        if (!r.glvalue)
          return {};
        Ids ids = r.value.outer;
        if (r.place)
          ids.insert(lend(*r.place, false, e->getExprLoc()));
        return ids;
      }

      // `node = node.child`: the assignment destroys what it is still reading from.
      auto check_overlap(const Result &to, const Expr *target, const Ids &from, const Expr *source) -> void
      {
        if (is_shared(target->getType())) // It copies first, and lets go of the old object last.
          return;
        std::set<const Type *> seen;
        if (from.empty() || !owns(target->getType(), source->getType().getCanonicalType().getUnqualifiedType(), seen))
          return;
        const auto within = [&](const Place &p) {
          return llvm::any_of(from, [&](int id) { return id >= 0 && overlaps(p, m_loans[id].place); });
        };
        if ((to.place && within(*to.place)) || llvm::any_of(to.value.outer, [&](int id) {
              return id >= 0 ? within(m_loans[id].place) : from.count(id) != 0;
            }))
          m_unit.error(source->getExprLoc(), "conflicting-borrow",
                       "this may be a part of what is being replaced. Move it into a variable of its own first");
      }

      auto rvalue(const Expr *e) -> Value
      {
        return load(eval(e), e->getExprLoc());
      }

      enum class Order
      {
        Open,       // C++ does not say which operand comes first.
        FirstFirst, // The first one does. The order of the others is open.
        LastFirst,  // Of two, the second one does.
      };

      // In `a.f(b)`, `a->f(b)`, `a(b)`, `a[b]`, `a << b` and `a >> b`, C++ evaluates `a` before `b`. In `a = b`,
      // `a += b` and the like it is the other way around, also if the operator is a function.
      static auto order_of(const Expr *call) -> Order
      {
        if (isa<CXXMemberCallExpr>(call))
          return Order::FirstFirst;
        const auto *o = dyn_cast<CXXOperatorCallExpr>(call);
        if (!o)
          return Order::Open;
        if (o->isAssignmentOp() && o->getNumArgs() == 2)
          return Order::LastFirst;
        const auto op = o->getOperator();
        return op == OO_Call || op == OO_Subscript || op == OO_LessLess || op == OO_GreaterGreater ? Order::FirstFirst
                                                                                                   : Order::Open;
      }

      static auto changes(const Access &a) -> bool
      {
        return a.write && !a.lent;
      }

      // Whether evaluating this runs no function, so that nothing has used what it lends.
      static auto only_names(const Expr *e) -> bool
      {
        const auto *cast = dyn_cast<CastExpr>(e);
        const auto *u = dyn_cast<UnaryOperator>(e);
        return isa<DeclRefExpr, MemberExpr, CXXThisExpr, MaterializeTemporaryExpr>(e) ||
               (u && (u->getOpcode() == UO_AddrOf || u->getOpcode() == UO_Deref)) ||
               (cast && cast->getCastKind() != CK_UserDefinedConversion &&
                cast->getCastKind() != CK_ConstructorConversion);
      }

      // Evaluates operands, and reports it if the result depends on an order that C++ leaves open.
      template<typename F> auto unordered(size_t n, const Stmt *at, F &&each, Order order = Order::Open) -> void
      {
        if (order == Order::LastFirst && n == 2)
        {
          each(1);
          each(0);
          return;
        }
        std::vector<size_t> starts;
        for (size_t i = 0; i < n; ++i)
        {
          starts.push_back(m_log.size());
          each(i);
        }
        starts.push_back(m_log.size());
        for (size_t i = order == Order::FirstFirst ? 1 : 0; i < n; ++i)
          for (size_t a = starts[i]; a < starts[i + 1]; ++a)
            for (size_t b = starts[i + 1]; b < m_log.size(); ++b)
              if ((changes(m_log[a]) || changes(m_log[b])) && overlaps(m_log[a].place, m_log[b].place))
              {
                m_unit.error(at->getBeginLoc(), "unsequenced",
                             "'" + describe(m_log[a].place) +
                                 "' is changed and used in one expression, and C++ does not say which comes first");
                return;
              }
      }

      // ---- Statements

      auto visit(const Stmt *s) -> void;
      auto visit_compound(const CompoundStmt *s, bool specs) -> void;
      auto visit_switch(const SwitchStmt *s) -> void;
      auto find_missing_cases(const SwitchStmt *s) -> void;
      auto visit_range_for(const CXXForRangeStmt *s) -> void;
      auto visit_own_range(const CXXForRangeStmt *s) -> void;
      auto visit_trusted(const Stmt *s, SourceLocation loc, const std::string &reason) -> void;
      auto visit_spec(const Stmt *s) -> void;
      auto places_in(const Mentions &mentions) -> std::vector<std::pair<Place, bool>>;
      auto touch(const Mentions &mentions, SourceLocation loc) -> void;
      auto declare_trusted(const VarDecl *v, const std::string &reason) -> void;
      auto declare(const VarDecl *v) -> void;
      auto leave(const Expr *value, SourceLocation loc) -> void;
      auto within(const Ids &ids, const Ids &allowed, const std::string &what, SourceLocation loc) -> void;

      enum class Test
      {
        Either,
        Always,
        Never,
      };

      struct Loop
      {
        const Stmt *stmt;
        std::function<Test()> test; // Walks the condition, and says how it can come out.
        const Stmt *body;
        const Expr *next = nullptr;
        bool body_first = false;
        const VarDecl *variable = nullptr; // Of a range-based for.
      };

      auto visit_loop(const Loop &loop) -> void;
      auto visit_round(const Loop &loop, Breaks &breaks) -> void;
      auto test(const Expr *condition) -> Test;

      // What holds after a condition was true, and after it was false.
      struct Split
      {
        State yes;
        State no;
      };

      auto split(const Expr *e) -> Split;
      auto decide(const Expr *condition) -> Split;
      auto null_test(const Expr *e) -> std::optional<std::pair<Place, bool>>;
      std::optional<State> m_else; // From test(): what holds when the condition is false.
      auto range_element(const Expr *e) -> std::optional<Result>;
      auto slots_of_base(Slots slots, const CastExpr *cast) -> Slots;

      auto refuse_iterator(const Expr *e, const std::string &why) -> void;
      auto bare_iterator(const Expr *e) -> const Expr *;
      auto iterator_named(const Expr *e) -> const Root *;
      auto container_of(const Value &v) -> std::optional<Place>;
      auto is_end(const Value &v) -> bool;
      auto positions_in(const Place &p) -> Ids;
      auto make_position(const Place &p, const Ids &through, Position kind, QualType type, SourceLocation loc) -> Value;
      auto keep_position(Value v, SourceLocation loc) -> Value;
      auto eval_container(const Expr *e) -> std::optional<Result>;
      auto need_element(const Expr *at, const Root *it, bool full) -> void;
      auto eval_erase(const CXXMemberCallExpr *c, const Root *keep) -> Value;
      auto eval_algorithm(const CallExpr *c, bool alone) -> std::optional<Value>;
      const Expr *m_erased = nullptr; // An algorithm whose result goes to erase(), together with end().
      auto eval_over_view(const CallExpr *c) -> bool;
      auto eval_position(const Expr *e, bool alone) -> Value;
      auto eval_insert(const CXXMemberCallExpr *c) -> Value;
      auto eval_range(const Algorithm &a, size_t step, std::vector<Value> &held) -> void;
      auto range_in(const Value &first, const Value &last) -> std::optional<Place>;
      auto eval_given(const Expr *e) -> Value;
      auto eval_accumulate(const CallExpr *c, const Algorithm &a) -> Value;
      auto eval_equal(const CallExpr *c, const Algorithm &a) -> Value;
      auto eval_copying(const CallExpr *c, const Algorithm &a, bool alone) -> Value;
      auto refuse_algorithm(const Expr *e, const Algorithm &a, const std::string &why) -> Value;
      auto uses_position(const Expr *e) -> std::optional<Result>;

      // Leaves scopes early: what they declare dies on this path only.
      auto leave_scopes(size_t keep, SourceLocation loc) -> void
      {
        for (size_t i = m_scopes.size(); i > keep; --i)
          for (auto root = m_scopes[i - 1].rbegin(); root != m_scopes[i - 1].rend(); ++root)
            die(*root, loc);
      }

      // Forgets variables that are gone, and borrows that nothing holds any more. Without this, a borrow that
      // ended on one path would seem to have ended for a variable that holds it only on another.
      // Only valid between statements, when no unfinished expression can hold a borrow.
      auto prune(State &state) -> void
      {
        if (!state.reachable || m_in_block != 0) // The expression around a block is not finished.
          return;
        std::set<const Root *> live;
        std::vector<const Root *> todo(m_temporaries.begin(), m_temporaries.end());
        for (const auto &scope : m_scopes)
          todo.insert(todo.end(), scope.begin(), scope.end());
        if (m_this)
          todo.push_back(m_this);
        if (m_kept)
          todo.push_back(m_kept);
        todo.insert(todo.end(), m_captures.begin(), m_captures.end());
        Ids held;
        while (!todo.empty())
        {
          const Root *root = todo.back();
          todo.pop_back();
          const auto it = live.insert(root).second ? state.values.find(root) : state.values.end();
          if (it == state.values.end())
            continue;
          Ids ids = it->second.outer;
          add(ids, all_of(it->second.slots));
          for (const int id : ids)
            if (id >= 0 && held.insert(id).second)
              todo.push_back(m_loans[id].place.root);
        }
        std::erase_if(state.values, [&](const auto &v) { return !live.count(v.first); });
        std::erase_if(state.moved, [&](const auto &m) { return !live.count(m.first.root); });
        std::erase_if(state.full, [&](const Place &f) { return !live.count(f.root); });
        std::erase_if(state.ended, [&](const auto &e) { return !held.count(e.first); });
        std::erase_if(state.made, [&](int id) { return !held.count(id); });
      }

      // Joins another path into this one, between statements.
      auto merge(State other) -> void
      {
        prune(other);
        prune(m_state);
        join(m_state, other);
      }

      auto full(const Expr *e) -> Value
      {
        const auto from = m_temporaries.size();
        Value v = rvalue(e);
        end_temporaries(from, e->getEndLoc());
        return v;
      }

      auto open_scope() -> void
      {
        m_scopes.emplace_back();
      }

      auto close_scope(SourceLocation loc) -> void
      {
        if (m_state.reachable)
          for (auto it = m_scopes.back().rbegin(); it != m_scopes.back().rend(); ++it)
            die(*it, loc);
        m_scopes.pop_back();
      }
    };

    // ---- Types ------------------------------------------------------------------------------------

    // The member that makes this class borrow without saying so: it leads to something, and the class has no destructor
    // that could free it. Trusted code is not checked, so without this nobody would notice.
    auto borrows_in_silence(const CXXRecordDecl *r) -> const FieldDecl *
    {
      if (!r || in_std(r) || r->isLambda() || !r->hasDefinition() || !r->hasTrivialDestructor() ||
          !lifetimes_of(r).empty() || trusted_reason(r))
        return nullptr;
      for (const CXXBaseSpecifier &b : r->getDefinition()->bases())
        if (const FieldDecl *f = borrows_in_silence(record_of(b.getType())))
          return f;
      for (const FieldDecl *f : r->getDefinition()->fields())
      {
        const QualType t = f->getType();
        const Shape shape = shape_of(pattern_of(f)->getType(), t, [](const char *) { return std::string(); });
        const bool says_static = shape.outer == "static" || llvm::any_of(shape.slots, [](const auto &slot) {
                                   return slot.second.count("static") != 0;
                                 });
        if (says_static || is_function_pointer(t))
          continue;
        if (t->isReferenceType() || !slots_of(t).empty())
          return f;
        if (const FieldDecl *inner = borrows_in_silence(record_of(t)))
          return inner;
      }
      return nullptr;
    }

    auto Checker::check_type(QualType t, SourceLocation loc, bool top) -> bool
    {
      const auto bad = [&](const std::string &rule, const std::string &text, std::vector<Note> notes = {}) {
        m_unit.error(loc, rule, text, std::move(notes));
        return false;
      };
      t = t.getCanonicalType();
      if (t.isVolatileQualified())
        return bad("unsupported", "volatile cannot be checked, so Strict does not accept it");
      if (t->isReferenceType())
      {
        if (!top)
          return bad("unsupported", "a reference inside a template argument is not supported yet");
        return check_type(t->getPointeeType(), loc, false);
      }
      if (t->isPointerType())
      {
        const QualType p = t->getPointeeType();
        if (const auto *f = p->getAs<FunctionProtoType>(); f && !f->isVariadic())
          return true; // What it takes and returns is checked where it is called.
        if (p->isFunctionType())
          return bad("unsupported", "pointers to functions with variable arguments are not supported yet");
        return p->isVoidType() || check_type(p, loc, false);
      }
      if (t->isBuiltinType() || t->isEnumeralType())
        return true;
      if (const auto *a = m_ctx.getAsConstantArrayType(t))
        return check_type(a->getElementType(), loc, false);
      const CXXRecordDecl *r = record_of(t);
      if (!r)
        return bad("unsupported", "the type '" + t.getAsString(m_ctx.getPrintingPolicy()) + "' is not supported yet");
      if (r->isUnion())
        return bad("banned", "unions are not allowed in Strict");
      if (is_format_string(r))
        return true;
      const Profile p = m_unit.profile_of(r);
      if (std_name(r) == "initializer_list")
        return bad("unsupported",
                   "a std::initializer_list borrows a list that is gone soon. It can only be a parameter");
      for (const auto &name : lifetimes_of(r))
        if (reserved(name) || !is_name(name))
          return bad("missing-lifetime", "a lifetime cannot be named '" + name + "'");
      if (p != Profile::System && !r->isLambda() && r->hasDefinition())
        if (const auto slots = slots_of(t); !slots.empty())
        {
          // The library, and code the compiler writes, copies objects without looking at signatures.
          for (const CXXMethodDecl *m : r->methods())
          {
            if (!copies_own_class(m))
              continue;
            const Shape from = signature_of(pattern_of(m), m).params[0];
            const std::string &outer = from.outer;
            if (reserved(outer) || llvm::is_contained(slots, outer))
              return bad("unsupported",
                         "copying '" + r->getNameAsString() +
                             "' borrows the object it was copied from, which library code would not notice");
            if (slots.size() > 1 && !llvm::all_of(from.slots, [](const auto &slot) {
                  return slot.second == std::set<std::string>{slot.first};
                }))
              return bad("unsupported", "'" + r->getNameAsString() +
                                            "' has more than one lifetime and its own way of "
                                            "copying them");
          }
        }
      // What goes in behind a const reference shows nowhere, so nobody would notice when it is gone.
      if (p != Profile::System && !r->isLambda() && r->hasDefinition())
        for (const FieldDecl *f : r->getDefinition()->fields())
          if (f->isMutable() && !slots_of(f->getType()).empty())
            return bad("unsupported",
                       "'" + r->getNameAsString() +
                           "' can be changed through a const reference, so Strict cannot follow borrows into it. Let "
                           "it own what it holds, for example a String or a std::string instead of a view");
      // In the project itself, what the class says is checked where it is defined.
      if (p != Profile::System && slots_of(t).empty() && m_unit.origin_of(r->getLocation()) == Origin::Believed)
        if (const FieldDecl *f = borrows_in_silence(r))
        {
          m_unit.error(loc, "hidden-borrow",
                       "'" + r->getQualifiedNameAsString() + "' is believed, but it has the member '" +
                           f->getNameAsString() +
                           "', and nothing says that it borrows. So it would not be noticed if what that leads to is "
                           "gone. The library must mark the class AU_LIFETIME, or the member AU_IN(static)",
                       {m_unit.note(f->getLocation(), "it is declared here")});
          return false;
        }
      if (p == Profile::System)
      {
        if (is_exception(r))
          return bad("exception",
                     "'" + r->getQualifiedNameAsString() + "' is made to be thrown, and Strict code may not throw");
        if (is_foreign_numbers(r))
          m_unit.foreign_types.insert(r->getDefinition());
        else if (!is_known(r) && !in_std(r))
          return bad("unknown-library",
                     "'" + r->getQualifiedNameAsString() +
                         "' comes from a system header, and the validator does not know what it "
                         "leads to. Keep it inside a small trusted class or function",
                     m_unit.why_not_relied_on(r));
        else if (!is_known(r))
          return bad("unknown-library", "'" + r->getQualifiedNameAsString() +
                                            "' is not in the validator's model of the standard library" +
                                            (has_hidden_rules(std_name(r)) ? ", and its type does not show the rules "
                                                                             "for using it"
                                                                           : ", and it may point to something that "
                                                                             "its type does not show"));
      }
      else if (p != Profile::Strict && p != Profile::Trusted && !trusted_reason(r))
        return bad("unchecked-call",
                   "'" + r->getQualifiedNameAsString() + "' is defined in a " + std::string(profile_name(p)) +
                       " file, so Strict cannot rely on it",
                   m_unit.why_not_relied_on(r));
      if (p != Profile::System && r->hasDefinition())
        for (const CXXBaseSpecifier &b : r->bases())
        {
          if (b.isVirtual())
            return bad("unsupported", "virtual base classes are not supported yet");
          if (!check_type(b.getType(), loc, false))
            return false;
          if (slots_of(b.getType()).empty())
            continue;
          if (holds_lambda(b.getType()))
            return bad("unsupported", "a base class that is or holds a lambda with captures is not supported yet");
          const auto own = slots_of(t);
          for (const auto &[slot, names] : shape_of_base(r, b))
            for (const auto &n : names)
              if (n != "static" && !llvm::is_contained(own, n))
                return bad("missing-lifetime",
                           n.empty() ? "the base class of '" + r->getNameAsString() +
                                           "' holds a borrow. Say which lifetime it has, as in Base<T AU_IN(a)>"
                                     : "'" + r->getNameAsString() + "' has a base class with the lifetime '" + n +
                                           "', so it needs AU_LIFETIME(" + n + ") too");
        }
      if (const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r))
      {
        const auto &args = spec->getTemplateArgs();
        for (unsigned i = 0; i < args.size(); ++i)
        {
          if (args[i].getKind() == TemplateArgument::Pack)
          {
            for (const auto &a : args[i].pack_elements())
              if (a.getKind() == TemplateArgument::Type && !check_type(a.getAsType(), loc, false))
                return false;
            continue;
          }
          if (args[i].getKind() != TemplateArgument::Type)
            continue;
          // Allocators, traits and deleters: the defaults are part of the model, others are not.
          if (is_policy(r, i))
          {
            if (is_default_policy(args[i].getAsType()))
              continue;
            if (std_name(r) == "unique_ptr")
            {
              if (!check_deleter(args[i].getAsType(), loc))
                return false;
              continue;
            }
            if (std_name(r) != "vector")
              return bad("unknown-library", is_table(r) ? "'" + r->getQualifiedNameAsString() +
                                                              "' has a comparison or hash of its own, which cannot "
                                                              "be checked. Give the key an operator< instead"
                                                        : std::string("custom traits are not in the model yet"));
            if (!check_type(args[i].getAsType(), loc, false))
              return false;
            for (const CXXMethodDecl *m : record_of(args[i].getAsType())->methods())
              if (m->getDeclName().isIdentifier() && m->getName() == "allocate" && !vouched(m, false))
                return bad("unsupported",
                           "the library writes to the memory an allocator returns, so allocate() must be "
                           "Trusted, or say why it is right in a trusted block");
            continue;
          }
          const QualType arg = args[i].getAsType();
          // The signature of a callback. It only names types. Members that hold one are checked on their own.
          if (p != Profile::System && arg->isFunctionProtoType())
            continue;
          if (i == 0 && is_table(r) && !known_order(arg, StringRef(std_name(r)).starts_with("unordered")))
            return bad("unknown-library", "'" + r->getQualifiedNameAsString() +
                                              "' would compare or hash its keys by functions that nobody checked. They "
                                              "can be numbers, enums, strings and pairs of them, and for a std::map or "
                                              "std::set, a class whose operator< is Strict or Trusted");
          if (std_name(r) == "span" && !arg.isConstQualified())
          {
            if (!top)
              return bad("unsupported", "a span of something that is not const is a mutable borrow. It can only be a "
                                        "variable, a parameter or a result");
            if (!slots_of(arg).empty())
              return bad("unsupported", "a span that can change borrows is not supported yet");
          }
          if (!check_type(arg, loc, false))
            return false;
        }
      }
      return true;
    }

    // What a unique_ptr calls when it lets go of its object.
    auto Checker::check_deleter(QualType t, SourceLocation loc) -> bool
    {
      const auto bad = [&](const std::string &text) {
        m_unit.error(loc, "unsupported", text);
        return false;
      };
      const CXXRecordDecl *r = record_of(t);
      if (!r || t->isReferenceType() || !r->hasDefinition() || r->isLambda() || in_std(r))
        return bad("a deleter has to be a class of its own");
      if (!check_type(t, loc, false))
        return false;
      if (r->getNumBases() != 0 || !r->lookup(&m_ctx.Idents.get("pointer")).empty())
        return bad("a deleter with a base class, or with a pointer type of its own, is not supported yet");
      const CXXMethodDecl *call = nullptr;
      for (const CXXMethodDecl *m : r->methods())
        if (m->getOverloadedOperator() == OO_Call)
        {
          if (call)
            return bad("a deleter with more than one operator() is not supported yet");
          call = m;
        }
      if (!call || !vouched(call, false))
        return bad("a deleter destroys an object that the library hands it, so its operator() must be Trusted, or say "
                   "why it is right in a trusted block");
      return true;
    }

    // ---- Expressions ------------------------------------------------------------------------------

    auto Checker::eval(const Expr *e) -> Result
    {
      const Iterator iterator = std::exchange(m_iterator, Iterator::Refused);
      if (!m_state.reachable)
        return {};
      m_visited.insert(e);
      e = e->IgnoreParens();
      m_visited.insert(e);
      const auto log = m_log.size();
      const auto used = llvm::scope_exit([&] {
        if (!only_names(e))
          for (size_t i = log; i < m_log.size(); ++i)
            m_log[i].lent = false;
      });

      if (isa<IntegerLiteral, CXXBoolLiteralExpr, ConceptSpecializationExpr, CharacterLiteral, FloatingLiteral,
              UnaryExprOrTypeTraitExpr, TypeTraitExpr, SizeOfPackExpr, CXXScalarValueInitExpr, ImplicitValueInitExpr>(
              e))
        return {{{}, fit({}, e->getType(), e->getType())}, {}, false, {}, {}, -1, false};
      if (isa<CXXNullPtrLiteralExpr, GNUNullExpr>(e))
        return {{{}, {{"", {}}}}, {}, false, {}, {}, -1, false};
      if (isa<StringLiteral>(e))
        return {{}, {}, true, {}, {}, -1, false};

      if (auto element = range_element(e))
        return std::move(*element);
      if (iterator == Iterator::Followed)
      {
        if (isa<ExprWithCleanups, MaterializeTemporaryExpr, CXXBindTemporaryExpr, ImplicitCastExpr>(e))
          m_iterator = iterator;
      }
      else if (is_position(e->getType()))
      {
        if (iterator == Iterator::Alone)
          return {eval_position(e, true), {}, false, {}, {}, -1, false};
        refuse_iterator(e,
                        "an iterator can only be checked in a local variable, a comparison, or a call of an algorithm "
                        "that the validator knows");
        return {};
      }
      else if (auto position = uses_position(e))
        return std::move(*position);
      // Made by the compiler, so its text is a constant that is never gone. fmt::runtime makes one that borrows.
      if (const auto *c = dyn_cast<ConstantExpr>(e);
          c && c->isImmediateInvocation() && is_format_string(record_of(c->getType())))
        return {{{}, {{"", {}}}}, {}, false, {}, {}, -1, false};
      if (const auto *c = dyn_cast<ConstantExpr>(e))
        return eval(c->getSubExpr());
      if (const auto *c = dyn_cast<SubstNonTypeTemplateParmExpr>(e))
        return eval(c->getReplacement());
      if (const auto *c = dyn_cast<ExprWithCleanups>(e))
        return eval(c->getSubExpr());
      if (const auto *c = dyn_cast<CXXBindTemporaryExpr>(e))
        return eval(c->getSubExpr());
      if (const auto *c = dyn_cast<StmtExpr>(e))
        return eval_block(c);
      if (const auto *c = dyn_cast<CXXDefaultArgExpr>(e))
        return eval(c->getExpr());
      if (const auto *c = dyn_cast<CastExpr>(e))
        return eval_cast(c);
      if (const auto *c = dyn_cast<UnaryOperator>(e))
        return eval_unary(c);
      if (const auto *c = dyn_cast<BinaryOperator>(e))
        return eval_binary(c);
      if (const auto *c = dyn_cast<MemberExpr>(e))
        return eval_member(c);
      if (const auto *c = dyn_cast<CXXConstructExpr>(e))
        return eval_construct(c);
      if (const auto *c = dyn_cast<InitListExpr>(e))
        return eval_init_list(c);
      if (const auto *c = dyn_cast<CXXStdInitializerListExpr>(e))
        return eval(c->getSubExpr());

      // Not allowed, but what is inside may have more to report.
      if (const auto *c = dyn_cast<CXXThrowExpr>(e))
      {
        m_unit.error(e->getExprLoc(), "exception", "Strict code may not throw");
        if (c->getSubExpr())
          rvalue(c->getSubExpr());
        return {};
      }
      if (const auto *c = dyn_cast<CXXNewExpr>(e))
      {
        m_unit.error(e->getExprLoc(), "raw-pointer",
                     "nothing says who owns what this makes. Use std::make_unique, or a container");
        for (const Expr *a : c->placement_arguments())
          rvalue(a);
        if (const auto size = c->getArraySize(); size && *size)
          rvalue(*size);
        if (c->getInitializer())
          rvalue(c->getInitializer());
        return {{{}, {{"", {}}}}, {}, false, {}, {}, -1, false};
      }
      if (const auto *c = dyn_cast<CXXDeleteExpr>(e))
      {
        m_unit.error(e->getExprLoc(), "raw-pointer",
                     "nothing checks that this is deleted only once. Let a unique_ptr own it");
        rvalue(c->getArgument());
        return {};
      }

      if (isa<SourceLocExpr>(e))
        return {{{}, fit({}, e->getType(), e->getType())}, {}, false, {}, {}, -1, false};
      if (const auto *c = dyn_cast<CXXRewrittenBinaryOperator>(e))
        return eval(c->getSemanticForm());
      if (const auto *c = dyn_cast<ArraySubscriptExpr>(e))
        return eval_subscript(c);
      if (isa<CXXThisExpr>(e))
      {
        Result r = this_object();
        Ids ids = borrow(r, !m_this->type.isConstQualified(), e->getExprLoc());
        add(ids, all_of(r.value.slots));
        return {{{}, {{"", ids}}}, {}, false, {}, {}, -1, false};
      }
      if (const auto *c = dyn_cast<DeclRefExpr>(e))
      {
        if (isa<EnumConstantDecl>(c->getDecl()))
          return {};
        if (const auto *f = dyn_cast<FunctionDecl>(c->getDecl()))
          return eval_function(f, e);
        const auto *binding = dyn_cast<BindingDecl>(c->getDecl());
        const bool captured = binding && m_vars.count(binding) != 0; // In a lambda it is a variable like any other.
        const auto [bound, member] =
            binding && !captured ? bound_member(binding) : std::pair<const VarDecl *, const FieldDecl *>();
        if (binding && !captured && (!member || bound->hasGlobalStorage()))
        {
          unsupported(e, "'" + binding->getNameAsString() + "', a structured binding of this kind,");
          return {};
        }
        const auto *v = binding ? bound : dyn_cast<VarDecl>(c->getDecl());
        if (!v && !captured)
        {
          unsupported(e, "this name");
          return {};
        }
        if (v && v->hasGlobalStorage())
        {
          use_lambda_type(v->getType());
          if (is_standard_output(v))
            return {{{}, fit({}, v->getType(), v->getType())}, {}, true, {}, {}, -1, false};
          if (!v->getType().getNonReferenceType().isConstQualified() || v->getType()->isReferenceType())
            m_unit.error(e->getExprLoc(), "mutable-global",
                         "'" + v->getNameAsString() +
                             "' is a global that can change. Strict code may not use it directly");
          return global_value(v, e->getExprLoc());
        }
        const auto it = m_vars.find(captured ? static_cast<const ValueDecl *>(binding) : v);
        if (v && v == m_declaring)
        {
          m_unit.error(e->getExprLoc(), "uninitialized",
                       "'" + cast<NamedDecl>(c->getDecl())->getNameAsString() + "' is used in its own initial value");
          return {};
        }
        if (it == m_vars.end() && m_lambda && !binding && v->isUsableInConstantExpressions(m_ctx))
          return {{{}, fit({}, v->getType(), v->getType())}, {}, true, {}, {}, -1, false}; // Used without a capture.
        if (it == m_vars.end())
        {
          unsupported(e, "the variable '" + c->getDecl()->getNameAsString() + "'");
          return {};
        }
        const Root *root = it->second;
        Result r;
        r.place = Place{root, root->is_ref, {}};
        r.glvalue = true;
        r.value.slots = contents(root);
        if (root->is_ref)
          r.value.outer = m_state.values[root].outer;
        return member ? eval_field(std::move(r), member, e, root->type.isConstQualified()) : r;
      }

      if (const auto *c = dyn_cast<MaterializeTemporaryExpr>(e))
      {
        const Value v = rvalue(c->getSubExpr());
        const Root *root = new_root("a temporary", c->getType(), false, e->getExprLoc());
        m_state.values[root].slots = fit(v.slots, c->getSubExpr()->getType(), c->getType());
        if (v.full)
          m_state.full.insert(Place{root, false, {}});
        if (c->getExtendingDecl())
          m_scopes.back().push_back(root);
        else
          m_temporaries.push_back(root);
        Result r;
        r.place = Place{root, false, {}};
        r.glvalue = true;
        r.value.slots = m_state.values[root].slots;
        return r;
      }

      if (const auto *c = dyn_cast<ConditionalOperator>(e))
      {
        const Split way = split(c->getCond());
        m_state = way.yes;
        Result a = eval(c->getTrueExpr());
        const bool a_full = known_full(a);
        if (!a.glvalue)
          a.value = load(a, c->getTrueExpr()->getExprLoc());
        else
        {
          // Which place it names is only known at run time, so borrow both.
          const bool mut = !c->getType().isConstQualified();
          a.value.outer = borrow(a, mut, e->getExprLoc());
        }
        State after_a = m_state;
        m_state = way.no;
        Result b = eval(c->getFalseExpr());
        const bool b_full = known_full(b);
        if (!b.glvalue)
          b.value = load(b, c->getFalseExpr()->getExprLoc());
        else
          b.value.outer = borrow(b, !c->getType().isConstQualified(), e->getExprLoc());
        join(m_state, after_a);
        Result r;
        r.glvalue = a.glvalue;
        r.value = a.value;
        r.value.full = a_full && b_full;
        add(r.value.outer, b.value.outer);
        for (const auto &[s, ids] : b.value.slots)
          add(r.value.slots[s], ids);
        return r;
      }

      if (const auto *c = dyn_cast<CXXOperatorCallExpr>(e))
        return eval_operator(c);
      if (const auto *c = dyn_cast<CXXMemberCallExpr>(e))
      {
        const auto *callee = dyn_cast<MemberExpr>(c->getCallee()->IgnoreParens());
        if (!callee || !c->getMethodDecl())
        {
          unsupported(e, "a call through a pointer to member");
          return {};
        }
        return eval_call(c->getMethodDecl(), in_std(c->getMethodDecl()) ? object_of(c) : callee->getBase(),
                         callee->isArrow(), ArrayRef<const Expr *>(c->getArgs(), c->getNumArgs()), e);
      }
      if (const auto *c = dyn_cast<CallExpr>(e))
      {
        const FunctionDecl *f = c->getDirectCallee();
        if (!f)
          return call_pointer(c);
        if (in_std(f) && c->getNumArgs() == 1)
        {
          const std::string name = f->getNameAsString();
          if (name == "move" || (name == "forward" && e->isXValue()))
            return eval_move(c->getArg(0), c->getExprLoc());
          if (name == "forward")
            return eval(c->getArg(0));
          if (name == "as_const")
          {
            Result r = eval(c->getArg(0));
            r.read_only = true;
            r.upgrade.reset();
            return r;
          }
        }
        if (const auto *through = dyn_cast<MemberExpr>(c->getCallee()->IgnoreParenImpCasts()))
          eval(through->getBase()); // A static function needs no object, but this still runs.
        return eval_call(f, nullptr, false, ArrayRef<const Expr *>(c->getArgs(), c->getNumArgs()), e);
      }

      if (const auto *c = dyn_cast<LambdaExpr>(e))
        return eval_lambda(c);

      unsupported(e, std::string("this expression (") + e->getStmtClassName() + ")");
      return {};
    }

    auto Checker::address_of(const Expr *e, SourceLocation loc) -> Result
    {
      Result r = eval(e);
      Ids ids = borrow(r, !e->getType().isConstQualified(), loc);
      for (const auto &[_, inner] : r.value.slots)
        add(ids, inner);
      return {{{}, {{"", ids}}}, {}, false, {}, {}, -1, false};
    }

    // What the base class part of an object holds, given what all of it holds.
    auto Checker::slots_of_base(Slots slots, const CastExpr *cast) -> Slots
    {
      QualType from = cast->getSubExpr()->getType();
      if (from->isPointerType())
        from = from->getPointeeType();
      const CXXRecordDecl *owner = record_of(from);
      for (const CXXBaseSpecifier *step : cast->path())
      {
        Slots inner;
        for (const CXXBaseSpecifier &b : owner->bases())
          if (&b == step)
            for (const auto &[slot, names] : shape_of_base(owner, b))
            {
              Ids &ids = inner[slot];
              for (const auto &n : names)
                if (const auto it = slots.find(n); it != slots.end())
                  add(ids, it->second);
                else if (n != "static")
                  add(ids, all_of(slots));
            }
        slots = std::move(inner);
        owner = record_of(step->getType());
      }
      return slots;
    }

    auto Checker::eval_cast(const CastExpr *e) -> Result
    {
      const Expr *sub = e->getSubExpr();
      m_unit.need_arithmetic(e);
      if (e->getCastKind() == CK_LValueToRValue && isa<ArraySubscriptExpr>(sub->IgnoreParens()))
        m_accessed = sub->IgnoreParens();
      if (e->getCastKind() != CK_LValueToRValue && e->getType()->isEnumeralType() && !in_enum_range(e, m_ctx))
        m_unit.error(
            e->getExprLoc(), "enum-range",
            "nothing checks that the enum can hold this value. Give the enum a fixed type, as in enum E : int");
      if (isa<CXXReinterpretCastExpr, CXXConstCastExpr, CXXDynamicCastExpr>(e))
      {
        m_unit.error(e->getExprLoc(), "banned",
                     std::string(cast<CXXNamedCastExpr>(e)->getCastName()) + " is not allowed in Strict");
        return {};
      }
      const CastKind kind = e->getCastKind();
      const bool to_void = kind == CK_BitCast && e->getType()->isVoidPointerType();
      const bool safe = isa<CXXStaticCastExpr>(e) && (to_void || kind == CK_NoOp || kind == CK_DerivedToBase);
      if (isa<ExplicitCastExpr>(e) && !safe && (e->isGLValue() || (e->getType()->isPointerType() && !is_null(sub))))
      {
        m_unit.error(e->getExprLoc(), "banned", "casts between references or pointers are not allowed in Strict");
        return {};
      }

      if (isa<ExplicitCastExpr>(e) && e->isXValue() && sub->isLValue())
      {
        // static_cast<T &&>(x) is std::move(x) in other words.
        if (kind == CK_NoOp)
          return eval_move(sub, e->getExprLoc());
        m_unit.error(e->getExprLoc(), "banned", "this moves a part of an object. Use std::move on the whole of it");
        return {};
      }

      switch (e->getCastKind())
      {
      case CK_LValueToRValue: {
        Value v = rvalue(sub);
        return {std::move(v), {}, false, {}, {}, -1, false};
      }
      case CK_NoOp:
        if (const auto *u = dyn_cast<UnaryOperator>(sub->IgnoreParens());
            u && u->getOpcode() == UO_AddrOf && e->getType()->isPointerType() && !is_function_pointer(e->getType()) &&
            e->getType()->getPointeeType().isConstQualified())
        {
          // `const T *p = &x` only ever borrows for reading.
          Result r = eval(u->getSubExpr());
          Ids ids = borrow(r, false, e->getExprLoc());
          add(ids, all_of(r.value.slots));
          return {{{}, {{"", ids}}}, {}, false, {}, {}, -1, false};
        }
        return eval(sub);
      case CK_FunctionToPointerDecay:
        return eval(sub);
      case CK_ArrayToPointerDecay:
        if (isa<StringLiteral, PredefinedExpr>(sub->IgnoreParens()))
          return {{{}, {{"", {}}}}, {}, false, {}, {}, -1, false};
        return address_of(sub, e->getExprLoc());
      case CK_BitCast:
        if (to_void)
          return eval(sub);
        break;
      case CK_NullToPointer:
        rvalue(sub);
        return {{{}, {{"", {}}}}, {}, false, {}, {}, -1, false};
      case CK_UserDefinedConversion:
      case CK_ConstructorConversion:
        return eval(sub);
      case CK_UncheckedDerivedToBase:
      case CK_DerivedToBase:
        // Library classes are built from base classes; that is not visible in the model.
        if (record_of(sub->getType()) && in_std(record_of(sub->getType())))
          return eval(sub);
        {
          const bool pointer = e->getType()->isPointerType();
          const QualType from = pointer ? sub->getType()->getPointeeType() : sub->getType();
          const QualType to = pointer ? e->getType()->getPointeeType() : e->getType();
          if (!check_type(from, e->getExprLoc(), false))
            return {};
          const CXXRecordDecl *base = record_of(to);
          bool forgets = !base;
          if (base && base->isPolymorphic())
            for (const auto &slot : slots_of(from)) // An overriding function can use all of them.
            {
              Slots one;
              for (const auto &other : slots_of(from))
                one[other];
              one[slot] = {-1};
              forgets |= all_of(slots_of_base(one, e)).empty();
            }
          if (!slots_of(from).empty() && forgets)
          {
            m_unit.error(e->getExprLoc(), "unsupported",
                         "a class cannot be used through a base class with virtual functions that does not have all of "
                         "its lifetimes, "
                         "because the borrows would be forgotten");
            return {};
          }
          Result r = eval(sub);
          if (!pointer)
          {
            r.value.slots = slots_of_base(r.value.slots, e);
            r.field_slots.clear();
            r.part = true;
          }
          return r;
        }
      case CK_ToVoid:
        load(eval(sub), e->getExprLoc());
        return {};
      case CK_IntegralCast:
      case CK_IntegralToBoolean:
      case CK_IntegralToFloating:
      case CK_FloatingToIntegral:
      case CK_FloatingToBoolean:
      case CK_FloatingCast:
      case CK_BooleanToSignedIntegral:
      case CK_PointerToBoolean:
        rvalue(sub);
        return {};
      default:
        break;
      }
      unsupported(e, std::string("this conversion (") + e->getCastKindName() + ")");
      return {};
    }

    auto Checker::eval_unary(const UnaryOperator *e) -> Result
    {
      if (e->getOpcode() == UO_Deref && isa<CXXThisExpr>(e->getSubExpr()->IgnoreParenImpCasts()))
        return eval_object(e->getSubExpr(), true);
      m_unit.need_arithmetic(e);
      const Expr *sub = e->getSubExpr();
      const auto loc = e->getExprLoc();
      switch (e->getOpcode())
      {
      case UO_Deref:
        rvalue(sub);
        m_unit.error(loc, "raw-pointer", "Strict code may not dereference a raw pointer");
        return {{}, {}, true, {}, {}, -1, false};
      case UO_AddrOf:
        if (sub->getType()->isFunctionType())
          return eval(sub);
        return address_of(sub, loc);
      case UO_PreInc:
      case UO_PreDec:
      case UO_PostInc:
      case UO_PostDec: {
        if (sub->getType()->isPointerType())
          m_unit.error(loc, "raw-pointer", "pointer arithmetic is not allowed in Strict");
        Result r = eval(sub);
        load(r, loc);
        assign(r, {}, sub->getType(), loc);
        return e->isGLValue() ? r : Result{};
      }
      case UO_Plus:
      case UO_Minus:
      case UO_Not:
      case UO_LNot:
        rvalue(sub);
        return {};
      default:
        unsupported(e, "this operator");
        return {};
      }
    }

    auto Checker::eval_binary(const BinaryOperator *e) -> Result
    {
      const Expr *lhs = e->getLHS();
      const Expr *rhs = e->getRHS();
      const auto loc = e->getExprLoc();
      m_unit.need_arithmetic(e);
      if (e->getOpcode() == BO_Assign && lhs->getType()->isScalarType() && isa<ArraySubscriptExpr>(lhs->IgnoreParens()))
        m_accessed = lhs->IgnoreParens();

      if (e->getOpcode() == BO_Comma)
      {
        load(eval(lhs), loc);
        return eval(rhs);
      }
      if (e->isLogicalOp())
      {
        Split way = split(e);
        m_state = std::move(way.yes);
        join(m_state, way.no);
        return {};
      }
      if (e->isPtrMemOp())
      {
        unsupported(e, "this operator");
        return {};
      }
      if (e->isEqualityOp() && lhs->getType()->isPointerType())
      {
        // Comparing addresses, as in `this != &other`, reads neither object.
        unordered(2, e, [&](size_t i) {
          const Expr *side = (i == 0 ? lhs : rhs)->IgnoreParenImpCasts();
          const auto *u = dyn_cast<UnaryOperator>(side);
          if (isa<CXXThisExpr>(side))
            return;
          if (u && u->getOpcode() == UO_AddrOf)
            alive(eval(u->getSubExpr()).value.outer, loc);
          else
            rvalue(i == 0 ? lhs : rhs);
        });
        return {};
      }
      if ((lhs->getType()->isPointerType() || rhs->getType()->isPointerType()) &&
          (e->isAdditiveOp() || e->isCompoundAssignmentOp()))
        m_unit.error(loc, "raw-pointer", "pointer arithmetic is not allowed in Strict");
      if (e->isAssignmentOp())
      {
        // C++17 evaluates the right side first.
        const Value v = rvalue(rhs);
        Result to = eval(lhs);
        if (e->isCompoundAssignmentOp())
          load(to, loc);
        assign(to, v, rhs->getType(), loc);
        to.upgrade.reset();
        return to;
      }
      if (e->isShiftOp())
      {
        rvalue(lhs);
        rvalue(rhs);
        return {};
      }
      unordered(2, e, [&](size_t i) { rvalue(i == 0 ? lhs : rhs); });
      return {};
    }

    // An element of an array. Nothing checks the index when the program runs, so it has to be checked here.
    auto Checker::eval_subscript(const ArraySubscriptExpr *e) -> Result
    {
      const auto loc = e->getExprLoc();
      const auto *decay = dyn_cast<ImplicitCastExpr>(e->getBase()->IgnoreParens());
      const auto *array = decay && decay->getCastKind() == CK_ArrayToPointerDecay
                              ? m_ctx.getAsConstantArrayType(decay->getSubExpr()->getType())
                              : nullptr;
      if (!array)
      {
        rvalue(e->getBase());
        rvalue(e->getIdx());
        m_unit.error(loc, "raw-pointer", "Strict code may not dereference a raw pointer");
        return {{}, {}, true, {}, {}, -1, false};
      }
      Expr::EvalResult index;
      const Expr *from = decay->getSubExpr()->IgnoreParens();
      const bool accessed = m_accessed == e;
      const auto *named = dyn_cast<DeclRefExpr>(from);
      if (accessed && isa<ArraySubscriptExpr>(from))
        m_accessed = from;
      if (!e->getIdx()->EvaluateAsInt(index, m_ctx))
      {
        rvalue(e->getIdx());
        // The compiler checks an index into an array whose size it sees. Not if the array is the last member of a
        // class, which some programs make longer than it says, and not if the element is only named, as in `&a[i]`.
        if (accessed && (isa<ArraySubscriptExpr>(from) || (named && isa<VarDecl>(named->getDecl()))))
          m_unit.need_array_bounds(loc);
        else
          m_unit.error(
              loc, "bounds",
              "nothing checks this index. Use a std::array, a container, a range-based for or a constant index");
      }
      else if (index.Val.getInt().isNegative() ||
               index.Val.getInt().getExtValue() >= static_cast<int64_t>(array->getZExtSize()))
        m_unit.error(loc, "bounds", "this index is outside the array");
      Result r = eval(decay->getSubExpr());
      const Ids inside = all_of(r.value.slots);
      r.value.slots.clear();
      for (const auto &slot : slots_of(e->getType()))
        r.value.slots[slot] = inside;
      r.field_slots.clear();
      r.part = true;
      return r;
    }

    // The library reads a char pointer up to its null, and trusts any length given with it. Only a literal, and
    // what c_str() returns, are known to be right.
    auto Checker::forbid_strings(ArrayRef<const Expr *> args, SourceLocation loc) -> void
    {
      for (size_t i = 0; i < args.size(); ++i)
      {
        if (!args[i]->getType()->isPointerType() && !args[i]->getType()->isArrayType())
          continue;
        const Expr *a = args[i]->IgnoreParenImpCasts();
        const bool sized =
            i + 1 < args.size() && !isa<CXXDefaultArgExpr>(args[i + 1]) && args[i + 1]->getType()->isIntegerType();
        const auto pointer = [&](size_t at) {
          return at < args.size() && (args[at]->getType()->isPointerType() || args[at]->getType()->isArrayType()) &&
                 !isa<CXXDefaultArgExpr>(args[at]);
        };
        if (pointer(i + 1) || (i > 0 && pointer(i - 1)))
        {
          m_unit.error(loc, "raw-pointer", "nothing checks that these two pointers belong to one string");
          return;
        }
        if (sized || !is_terminated(a))
          m_unit.error(loc, "raw-pointer",
                       sized ? "nothing checks that the pointer has this many elements"
                             : "the library would read through this pointer, which may be null or not null-terminated");
      }
    }

    // The object of a member access or a method call.
    auto Checker::eval_object(const Expr *e, bool arrow) -> Result
    {
      if (!arrow)
        return eval(e);
      const Expr *base = e->IgnoreParenImpCasts();
      if (isa<CXXThisExpr>(base))
      {
        // A member of a base class, perhaps of a base of that one.
        std::vector<const CastExpr *> casts;
        for (const Expr *x = e->IgnoreParens(); x != base; x = cast<ImplicitCastExpr>(x)->getSubExpr()->IgnoreParens())
          if (const auto *c = cast<ImplicitCastExpr>(x);
              c->getCastKind() == CK_UncheckedDerivedToBase || c->getCastKind() == CK_DerivedToBase)
            casts.insert(casts.begin(), c);
        Result r = this_object();
        for (const CastExpr *c : casts)
          r.value.slots = slots_of_base(std::move(r.value.slots), c);
        return r;
      }
      if (const auto *op = dyn_cast<CXXOperatorCallExpr>(base); op && op->getOperator() == OO_Arrow)
      {
        // The object, unless the pointer cannot be trusted.
        Result r = eval(op);
        if (r.glvalue)
          return r;
        m_unit.error(e->getExprLoc(), "raw-pointer",
                     "this operator-> gives a pointer that may be null, or that could change something const. Every "
                     "return in it must give the address of something, or be trusted");
        return {{}, {}, true, {}, {}, -1, false};
      }
      else
        rvalue(e);
      m_unit.error(e->getExprLoc(), "raw-pointer", "Strict code may not dereference a raw pointer");
      return {{}, {}, true, {}, {}, -1, false};
    }

    auto Checker::eval_member(const MemberExpr *e) -> Result
    {
      const auto *field = dyn_cast<FieldDecl>(e->getMemberDecl());
      if (!field)
      {
        eval(e->getBase()); // It has no use, but it runs.
        if (const auto *v = dyn_cast<VarDecl>(e->getMemberDecl()); v && v->getType().isConstQualified())
        {
          return global_value(v, e->getExprLoc());
        }
        if (isa<EnumConstantDecl>(e->getMemberDecl()))
          return {};
        unsupported(e, "this member");
        return {};
      }
      if (const CallExpr *c = named_call(e->getBase(), "from_chars"); c && field->getName() == "ec")
        m_parsed = c;
      // Clang forgets the const when it converts to the base class that has the field.
      bool constant = false;
      for (const Expr *x = e->getBase()->IgnoreParens();;)
      {
        const QualType t = x->getType();
        constant |= (t->isPointerType() ? t->getPointeeType() : t).isConstQualified();
        const auto *c = dyn_cast<ImplicitCastExpr>(x);
        if (!c || (c->getCastKind() != CK_DerivedToBase && c->getCastKind() != CK_UncheckedDerivedToBase &&
                   c->getCastKind() != CK_NoOp))
          break;
        x = c->getSubExpr()->IgnoreParens();
      }
      return eval_field(eval_object(e->getBase(), e->isArrow()), field, e, constant);
    }

    auto Checker::eval_field(Result r, const FieldDecl *field, const Expr *at, bool constant) -> Result
    {
      r.value.full = false;
      r.promised = nullptr;
      if (is_promised(field))
      {
        r.promised = field;
        // Not known yet while a constructor makes the object, or when it may have been moved from.
        r.value.full = !(r.place && r.place->root == m_this && (m_unsettled || m_making));
      }
      if (field->getParent()->isUnion())
        m_unit.error(at->getExprLoc(), "banned", "nothing checks which member of a union is in use");
      if (field->isMutable())
        m_unit.error(
            at->getExprLoc(), "banned",
            "a mutable field can change behind a shared borrow. Auxid's Cell, Atomic and Mutex can do that safely");
      const Shape shape =
          shape_of(pattern_of(field)->getType(), field->getType(), [](const char *) { return std::string(); });
      const Slots owner = std::move(r.value.slots);
      const auto look = [&](const std::set<std::string> &names) {
        Ids ids;
        for (const auto &n : names)
          if (const auto it = owner.find(n); it != owner.end())
            add(ids, it->second);
          else if (n != "static")
            for (const auto &[_, all] : owner) // An unannotated field: assume it may hold any of them.
              add(ids, all);
        return ids;
      };
      r.value.slots.clear();
      for (const auto &[s, names] : shape.slots)
        r.value.slots[s] = look(names);

      r.must_be_static = shape.outer == "static";
      for (const auto &[_, names] : shape.slots)
        r.must_be_static |= names.count("static") != 0;

      if (is_mutable_member(field))
      {
        // What it refers to counts as a part of the object: whoever can use the object can use it, and nobody else.
        // So it can only be changed through an object that can be changed too.
        Ids ids = look({shape.outer});
        alive(ids, at->getExprLoc());
        if (r.place)
        {
          r.place->path.push_back(field);
          if (r.place->deref) // The reference to the object ends before anything that the object borrows.
            std::erase_if(ids, [](int id) { return id < 0; });
        }
        add(r.value.outer, ids);
        r.value.slots.clear();
        r.field_slots.clear();
        r.part = false;
        r.must_be_static = false;
        r.read_only |= constant;
        return r;
      }
      if (field->getType()->isReferenceType())
      {
        // Following a shared reference. What it refers to outlives the object it was found in.
        load(Result{{r.value.outer, {}}, r.place, true, {}, {}, -1, false}, at->getExprLoc());
        Result out;
        out.glvalue = true;
        out.read_only = true;
        out.value.outer = look({shape.outer});
        out.value.slots = std::move(r.value.slots);
        return out;
      }
      const bool direct = r.place && r.place->path.empty();
      if (r.place)
        r.place->path.push_back(field);
      r.field_slots.clear();
      if (const auto *parent = cast<CXXRecordDecl>(field->getParent());
          direct && !lifetimes_of(parent).empty() &&
          record_of(r.place->root->type) == record_of(m_ctx.getCanonicalTagType(parent)))
        r.field_slots = shape.slots;
      if (is_mutable_span(field->getType()))
        r.read_only |= constant;
      return r;
    }

    auto Checker::eval_init_list(const InitListExpr *e) -> Result
    {
      if (e->isSyntacticForm() && e->getSemanticForm())
        e = e->getSemanticForm();
      const QualType t = e->getType();
      Result out;
      for (const auto &s : slots_of(t))
        out.value.slots[s];
      if (e->isTransparent() || t->isScalarType())
        return e->getNumInits() == 1 ? Result{rvalue(e->getInit(0)), {}, false, {}, {}, -1, false} : out;

      const CXXRecordDecl *r = record_of(t);
      if (t->isArrayType())
      {
        // Only the storage behind an initializer_list.
        for (const Expr *i : e->inits())
          for (const auto &[_, ids] : rvalue(i).slots)
            add(out.value.slots[""], ids);
        return out;
      }
      if (r && in_std(r) && is_known(r) && e->getNumInits() == 0)
        return out;
      if (!r || r->isUnion())
      {
        unsupported(e, "this initializer");
        return out;
      }
      unsigned i = 0;
      const auto put = [&](const std::set<std::string> &names, const Ids &ids, const char *what, const Expr *init) {
        for (const auto &n : names)
          if (n == "static")
            only_static(ids, what, init->getExprLoc());
          else if (out.value.slots.count(n))
            add(out.value.slots[n], ids);
          else
            for (auto &[_, slot] : out.value.slots)
              add(slot, ids);
      };
      for (const CXXBaseSpecifier &b : r->bases())
      {
        if (i >= e->getNumInits())
          break;
        const Expr *init = e->getInit(i++);
        const Value v = rvalue(init);
        const Slots fitted = fit(v.slots, init->getType(), b.getType());
        for (const auto &[s, names] : shape_of_base(r, b))
          if (const auto it = fitted.find(s); it != fitted.end())
            put(names, it->second, "this base class", init);
      }
      for (const FieldDecl *f : r->fields())
      {
        if (i >= e->getNumInits())
          break;
        if (f->isUnnamedBitField()) // It has no initializer.
          continue;
        const Expr *init = e->getInit(i++);
        const Shape shape =
            shape_of(pattern_of(f)->getType(), f->getType(), [](const char *) { return std::string(); });
        if (isa<CXXDefaultInitExpr>(init))
          continue; // Checked with the class.
        Result v = eval(init);
        if (f->getType()->isReferenceType())
        {
          const Ids ids = borrow(v, mutable_target(f->getType()), init->getExprLoc());
          if (is_mutable_member(f))
            mark_mutable(ids);
          put({shape.outer}, ids, "this field", init);
        }
        else
          v.value = load(v, init->getExprLoc());
        const Slots fitted = fit(v.value.slots, init->getType(), f->getType());
        for (const auto &[s, ids] : fitted)
          put(shape.slots.at(s), ids, "this field", init);
      }
      return out;
    }

    // True when a library type that holds borrows may end up borrowing the argument itself. A view made from a
    // string borrows the string, and the conversion can happen inside the library, as in pair<int, string_view>.
    // `at` is the element a pair makes from it, or -1. A copy only borrows what the original does.
    static auto converts(const Expr *arg, const CXXRecordDecl *r, int at = -1) -> bool
    {
      const QualType t = arg->getType().getCanonicalType().getUnqualifiedType();
      const CXXRecordDecl *from = record_of(t);
      if (!arg->isGLValue() || std_name(from) == "nullopt_t" || t->isNullPtrType())
        return false;
      if (is_view(r))
        return t->isArrayType() || (from && !is_view(from));
      const auto elements = elements_of(r);
      for (size_t i = 0; i < elements.size(); ++i)
        if ((at < 0 || static_cast<size_t>(at) == i) && elements[i].getUnqualifiedType() == t)
          return false;
      if (from && from->getCanonicalDecl() == r->getCanonicalDecl())
        return false;
      if (t->isArrayType() || (from && !is_view(from)))
        return true;
      // A number, a pointer or a view. A class of this project may borrow the variable that holds it.
      bool may = false;
      for (const QualType e : elements)
        each_held(e, [&](QualType x) { may |= user_class(x) && !slots_of(x).empty(); });
      return may;
    }

    // How a library function makes an object from arguments that it was given: by a constructor, or one member at a
    // time.
    struct Maker
    {
      const CXXConstructorDecl *ctor = nullptr;
      const CXXParenListInitExpr *members = nullptr;
    };

    // Where `f`, or a library function that it calls, makes a `to` from `count` arguments. Neither is set if that is
    // not clear.
    auto maker_in(const FunctionDecl *f, QualType to, size_t count) -> Maker
    {
      struct Finder : RecursiveASTVisitor<Finder>
      {
        QualType to;
        size_t count;
        std::vector<const FunctionDecl *> open;
        std::set<const Decl *> ctors;
        Maker found;
        bool members = false;

        auto VisitCXXNewExpr(CXXNewExpr *e) -> bool
        {
          if (!e->getInitializer() || e->getAllocatedType().getCanonicalType().getUnqualifiedType() != to)
            return true;
          const Expr *made = e->getInitializer()->IgnoreImplicit();
          if (const auto *c = dyn_cast<CXXConstructExpr>(made))
          {
            const auto given = llvm::count_if(c->arguments(), [](const Expr *a) { return !isa<CXXDefaultArgExpr>(a); });
            const bool copies = c->getConstructor()->isCopyOrMoveConstructor(); // When a vector grows.
            if (static_cast<size_t>(given) == count && !copies)
            {
              found.ctor = c->getConstructor();
              ctors.insert(found.ctor->getCanonicalDecl());
            }
          }
          else if (const auto *l = dyn_cast<CXXParenListInitExpr>(made);
                   l && l->getUserSpecifiedInitExprs().size() == count)
          {
            found.members = l;
            members = true;
          }
          return true;
        }

        auto VisitCallExpr(CallExpr *e) -> bool
        {
          if (e->getDirectCallee())
            open.push_back(e->getDirectCallee());
          return true;
        }

        auto VisitCXXConstructExpr(CXXConstructExpr *e) -> bool
        {
          open.push_back(e->getConstructor());
          return true;
        }
      };

      static std::map<const FunctionDecl *, Maker> known; // Cleared with each translation unit.
      static unsigned of = 0;
      if (std::exchange(of, unit_number()) != unit_number())
        known.clear();
      const auto [it, added] = known.try_emplace(f);
      if (!added)
        return it->second;
      Finder finder;
      finder.to = to;
      finder.count = count;
      finder.open = {f};
      std::set<const FunctionDecl *> seen;
      while (!finder.open.empty())
      {
        const FunctionDecl *g = finder.open.back();
        finder.open.pop_back();
        const FunctionDecl *def = nullptr;
        if (!in_std(g) || !g->hasBody(def) || !seen.insert(def).second)
          continue;
        finder.TraverseStmt(def->getBody());
        if (const auto *c = dyn_cast<CXXConstructorDecl>(def))
          for (const CXXCtorInitializer *i : c->inits())
            finder.TraverseStmt(i->getInit());
      }
      if (finder.ctors.size() + (finder.members ? 1 : 0) == 1)
        it->second = finder.found;
      return it->second;
    }

    auto is_text(QualType t) -> bool
    {
      const std::string n = std_name(record_of(t.getNonReferenceType()));
      return n == "basic_string" || n == "basic_string_view";
    }

    // Whether the library can turn the argument into a `to` without running code of the project.
    auto converts_plainly(const Expr *arg, QualType to) -> bool
    {
      to = to.getNonReferenceType().getCanonicalType().getUnqualifiedType();
      const QualType from = arg->getType().getNonReferenceType().getCanonicalType().getUnqualifiedType();
      if (from == to)
        return true;
      if (to->isArithmeticType())
        return from->isArithmeticType() || from->isUnscopedEnumerationType();
      if (is_text(to))
        return is_text(from) || isa<StringLiteral>(arg->IgnoreParenImpCasts());
      return (is_smart(to) && from->isNullPtrType()) ||
             (std_name(record_of(to)) == "optional" && std_name(record_of(from)) == "nullopt_t");
    }

    // Checks that the library function `f` may make a `to` from `args`, which are evaluated by the caller. No code of
    // the project may run that nobody looks at.
    auto Checker::made_in_place(const FunctionDecl *f, QualType to, ArrayRef<const Expr *> args, const Expr *at) -> void
    {
      const auto loc = at->getExprLoc();
      to = to.getCanonicalType().getUnqualifiedType();
      if (args.empty() || to->isArrayType())
        return;
      const CXXRecordDecl *r = record_of(to);
      if (args.size() == 1 && same_type(args[0]->getType(), to))
        return handed(to, args, loc);
      m_unit.need_library_arithmetic(f, loc);
      const auto refuse = [&](const Expr *a) {
        unsupported(a, "an argument that the library would convert, by code that nobody has looked at,");
      };
      if (!r)
      {
        if (args.size() != 1 || !converts_plainly(args[0], to))
          refuse(args[0]);
        return;
      }
      if (is_modelled(r))
      {
        const auto elements = elements_of(r);
        const std::string name = std_name(r);
        for (size_t i = 0; i < args.size(); ++i)
        {
          const QualType element = name == "pair" && args.size() == 2 ? elements[i]
                                   : name == "optional"               ? elements[0]
                                                                      : QualType();
          if (!element.isNull() && user_class(element)
                  ? !same_type(args[i]->getType(), element)
                  : user_class(args[i]->getType().getNonReferenceType()) != nullptr)
            return refuse(args[i]);
        }
        return handed(to, args, loc);
      }

      const Maker maker = user_class(to) ? maker_in(f, to, args.size()) : Maker{};
      std::vector<QualType> types;
      if (maker.members && cast<CXXRecordDecl>(r)->getNumBases() == 0)
      {
        for (const FieldDecl *field : r->fields())
          if (!field->isUnnamedBitField() && types.size() < args.size())
            types.push_back(field->getType());
      }
      else if (const CXXConstructorDecl *c = maker.ctor; c && c->isUserProvided() && !c->isInheritingConstructor() &&
                                                         !c->getInheritedConstructor() && !c->isVariadic())
      {
        if (!relied_on(c))
        {
          m_unit.error(loc, "unchecked-call",
                       "'" + c->getQualifiedNameAsString() +
                           "' is not in a Strict or Trusted file, so Strict cannot rely on it. Call it from a trusted "
                           "block",
                       {m_unit.note(c->getLocation(), "it is declared here")});
          return;
        }
        if (!check_caller(m_unit, c, {}, loc))
          return;
        const Signature sig = signature_of(pattern_of(c), c);
        const bool forever = llvm::any_of(sig.params, [](const Shape &s) {
          return s.outer == "static" ||
                 llvm::any_of(s.slots, [](const auto &slot) { return llvm::is_contained(slot.second, "static"); });
        });
        if (!sig.problem.empty() || !sig.needs.empty() || forever)
        {
          unsupported(at, "a constructor whose arguments have lifetimes of their own, called by the library,");
          return;
        }
        for (const ParmVarDecl *p : c->parameters())
          types.push_back(p->getType());
        check_threads(m_unit, c, args, loc);
        check_later(c, args, loc);
      }
      if (types.size() < args.size())
      {
        unsupported(at, f->getNameAsString() + " calling this constructor with arguments");
        return;
      }
      for (size_t i = 0; i < args.size(); ++i)
      {
        const QualType t = types[i];
        const bool taken = t->isRValueReferenceType() && !args[i]->isLValue();
        bool calls = false;
        each_held(t, [&](QualType x) { calls |= record_of(x) && record_of(x)->isLambda(); });
        if ((mutable_target(t) && !taken) || holds_mutable(t.getNonReferenceType()) || calls)
          return unsupported(args[i], "a constructor that may change its argument, called by the library,");
        bool pointer = false;
        each_held(t, [&](QualType x) { pointer |= x->isPointerType(); });
        if (pointer)
        {
          m_unit.error(args[i]->getExprLoc(), "raw-pointer",
                       "the library would hand this pointer to a constructor that nobody checked it for");
          return;
        }
        if (!converts_plainly(args[i], t))
          return refuse(args[i]);
      }
    }

    // Whether moving such an object, or swapping two of them, runs no code of the project.
    auto moves_plainly(QualType t, std::set<const Type *> &seen) -> bool
    {
      t = t.getCanonicalType().getUnqualifiedType();
      if (const auto *a = dyn_cast<ConstantArrayType>(t.getTypePtr()))
        return moves_plainly(a->getElementType(), seen);
      const CXXRecordDecl *r = record_of(t);
      // A type without a definition is only named, for example by a std::shared_ptr to it. No element has one inside.
      if (!r || !r->hasDefinition() || !seen.insert(t.getTypePtr()).second)
        return true;
      const auto inside = [&](QualType x) { return moves_plainly(x, seen); };
      if (in_std(r))
        return llvm::all_of(type_args(r), inside);
      if (is_sortable(r))
        return true;
      const auto copies = [](const CXXMethodDecl *m) {
        const auto *c = dyn_cast<CXXConstructorDecl>(m);
        return c ? c->isCopyOrMoveConstructor() : m->isCopyAssignmentOperator() || m->isMoveAssignmentOperator();
      };
      if (r->isLambda() ||
          llvm::any_of(r->methods(), [&](const CXXMethodDecl *m) { return copies(m) && m->isUserProvided(); }))
        return false;
      // A `swap` of its own is found next to the class, or among its friends.
      const IdentifierInfo &swap = r->getASTContext().Idents.get("swap");
      if (!r->getEnclosingNamespaceContext()->lookup(&swap).empty() || r->hasFriends())
        return false;
      return llvm::all_of(type_args(r), inside) &&
             llvm::all_of(r->bases(), [&](const CXXBaseSpecifier &b) { return inside(b.getType()); }) &&
             llvm::all_of(r->fields(), [&](const FieldDecl *f) { return inside(f->getType()); });
    }

    // Why the library may not call `e` with elements of a container. Empty if it may.
    auto Checker::calls_for_each(const Expr *e, QualType element, unsigned count, bool tests) -> std::string
    {
      const CXXRecordDecl *r = record_of(e->getType());
      const CXXMethodDecl *op = r && r->isLambda() ? r->getLambdaCallOperator() : nullptr;
      if (!op || !op->isConst())
        return "it would call something that is not a lambda, or one that is mutable";
      if (r->isGenericLambda())
        return count == 1 && tests ? "" : "the parameters of the lambda have no types";
      if (tests && !op->getReturnType()->isBooleanType())
        return "the lambda does not return a bool";
      if (op->getNumParams() != count)
        return "the lambda takes something else";
      for (const ParmVarDecl *p : op->parameters())
      {
        const QualType t = p->getType().getNonReferenceType();
        if (!same_type(t, element) && (user_class(t) || user_class(element)))
          return "the library would convert an element for the lambda";
      }
      return {};
    }

    // Checks what is handed to the library to make or change a `to`. It follows pointers, and calls constructors,
    // that the checker does not see.
    auto Checker::handed(QualType to, ArrayRef<const Expr *> args, SourceLocation loc) -> void
    {
      to = to.getNonReferenceType().getCanonicalType().getUnqualifiedType();
      const CXXRecordDecl *r = record_of(to);
      if (!r)
        return;
      const auto pointer = [&](const Expr *a) {
        return !isa<CXXDefaultArgExpr>(a) && (a->getType()->isPointerType() || a->getType()->isArrayType()) &&
               !is_null(a);
      };
      const auto refuse = [&](const Expr *a, const std::string &why) {
        m_unit.error(a->getExprLoc(), "raw-pointer", why);
      };

      // Conversions between library classes happen one element at a time.
      bool has_string = false;
      std::vector<QualType> owned;
      std::vector<QualType> owners;
      const auto own_deleter = [](QualType x) {
        const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(record_of(x));
        return spec && spec->getTemplateArgs().size() > 1 &&
               std_name(record_of(spec->getTemplateArgs()[1].getAsType())) != "default_delete";
      };
      // Whether the deleter of `now` is made from that of `x` by a trusted constructor. It then says that it knows how
      // to destroy what `x` had.
      const auto takes_over = [&](QualType now, QualType x) {
        const auto deleter = [](QualType y) -> const CXXRecordDecl * {
          const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(record_of(y));
          return spec && spec->getTemplateArgs().size() > 1 ? record_of(spec->getTemplateArgs()[1].getAsType())
                                                            : nullptr;
        };
        const CXXRecordDecl *into = deleter(now);
        const CXXRecordDecl *had = deleter(x);
        if (!into || !had || into == had || !into->hasDefinition() || in_std(into))
          return false;
        const auto fits = [&](const FunctionDecl *f) {
          return isa<CXXConstructorDecl>(f) && f->getNumParams() == 1 &&
                 record_of(f->getParamDecl(0)->getType().getNonReferenceType()) == had && trusted_reason(f);
        };
        return llvm::any_of(into->decls(), [&](const Decl *d) {
          if (const auto *f = dyn_cast<FunctionDecl>(d))
            return fits(f);
          const auto *made = dyn_cast<FunctionTemplateDecl>(d);
          return made && llvm::any_of(made->specializations(), fits);
        });
      };
      each_held(to, [&](QualType x) {
        const std::string n = std_name(record_of(x));
        has_string |= n == "basic_string" || n == "basic_string_view" || n == "filesystem::path";
        if (is_smart(x))
        {
          owned.push_back(elements_of(record_of(x))[0].getUnqualifiedType());
          owners.push_back(x.getUnqualifiedType());
        }
      });
      for (const Expr *a : args)
      {
        const QualType from = a->getType().getCanonicalType().getUnqualifiedType();
        if (from == to || !record_of(from))
          continue;
        each_held(from, [&](QualType x) {
          if (x->isPointerType() && (has_string || !owned.empty()))
            refuse(a, "the library would follow a pointer inside this");
          if (!is_smart(x))
            return;
          const QualType had = elements_of(record_of(x))[0].getUnqualifiedType();
          if (!owners.empty() && llvm::all_of(owners, [&](QualType now) { return takes_over(now, x); }))
            return;
          for (const QualType now : owners)
            if (now != x.getUnqualifiedType() && (own_deleter(now) || own_deleter(x)))
              return m_unit.error(a->getExprLoc(), "banned", "this would be deleted by another deleter");
          for (const QualType now : owned)
            if (now != had)
              if (const CXXRecordDecl *base = record_of(now);
                  !base || !base->hasDefinition() || !base->getDestructor() || !base->getDestructor()->isVirtual())
                m_unit.error(a->getExprLoc(), "banned",
                             "this would be deleted as another type, whose destructor is not virtual");
        });
      }

      const std::string name = std_name(r);
      if (const CXXRecordDecl *user = user_class(to))
      {
        for (const CXXConstructorDecl *c : user->ctors())
          for (const ParmVarDecl *p : c->parameters())
            if (args.size() == 1 && c->getNumParams() >= 1 && p->getType()->isLValueReferenceType() &&
                mutable_target(p->getType()) && args[0]->isLValue() && !args[0]->getType().isConstQualified())
              return unsupported(args[0], "a constructor that may change its argument, called by the library,");
        for (const Expr *a : args)
          if (pointer(a) && holds_raw(a->getType()))
            refuse(a, "the library would hand this pointer to a constructor that nobody checked it for");
      }
      else if (name == "basic_string" || name == "basic_string_view" || name == "filesystem::path")
        forbid_strings(args, loc);
      else if (owns_stream(r))
        forbid_strings(args.take_front(1), loc); // How to open it comes second, and is no length.
      else if (is_stream(r))
        m_unit.error(loc, "unknown-library",
                     "nothing says who owns the buffer of this stream. Use a string stream or a file stream");
      else if (!is_modelled(r))
      {
        for (const Expr *a : args)
          if (pointer(a))
            refuse(a, "the library may follow this pointer");
      }
      else if (name == "span")
      {
        for (const Expr *a : args)
          if (pointer(a) && !a->getType()->isArrayType())
            refuse(a, "nothing checks that the pointer has this many elements");
      }
      else if (name == "vector")
      {
        for (const Expr *a : args)
          if (pointer(a) &&
              a->getType().getCanonicalType().getUnqualifiedType() != elements_of(r)[0].getUnqualifiedType())
            refuse(a, "the library would read through this pointer, and nothing checks where it ends");
      }
      else if (is_smart(to))
      {
        for (const Expr *a : args)
          if (pointer(a))
            refuse(a, "nothing says who owns this pointer. Use " +
                          std::string(is_shared(to) ? "make_shared" : "make_unique"));
        if (is_shared(to) && args.size() > 1)
          unsupported(args[1], "a shared_ptr with a deleter, or that points into something else,");
      }
      else if (is_table(r))
      {
        const auto given = args.take_while([](const Expr *a) { return !isa<CXXDefaultArgExpr>(a); });
        for (const Expr *a : given)
          if (given.size() > 1 || (!same_type(a->getType().getNonReferenceType(), to) &&
                                   std_name(record_of(a->getType())) != "initializer_list"))
          {
            m_unit.error(loc, "unknown-library",
                         "this way to make a " + name + " cannot be checked. Make it empty, or from a list in braces");
            return;
          }
      }
      else if (name == "optional" && std_name(args.empty() ? nullptr : record_of(args[0]->getType())) != "optional" &&
               std_name(args.empty() ? nullptr : record_of(args[0]->getType())) != "nullopt_t")
        handed(elements_of(r)[0], args, loc);
      else if (name == "pair" && args.size() == 2)
        for (size_t i = 0; i < 2; ++i)
          handed(elements_of(r)[i], args[i], loc);
    }

    // True when nothing unchecked runs if a map or set compares such keys, or hashes them. A tree or a hash table stays
    // whole even if a comparison gives strange answers.
    auto Checker::known_order(QualType t, bool hashed) -> bool
    {
      t = t.getCanonicalType();
      if (t->isIntegralOrEnumerationType())
        return true;
      const CXXRecordDecl *r = record_of(t);
      const std::string n = std_name(r);
      if (n == "pair")
        return llvm::all_of(type_args(r), [&](QualType x) { return known_order(x, hashed); });
      if (n == "basic_string" || n == "basic_string_view" || n == "shared_ptr" || n == "unique_ptr")
        return true;
      const CXXRecordDecl *user = user_class(t);
      if (hashed || !user)
        return false;

      // An operator< of its own, which takes exactly such objects.
      std::vector<const FunctionDecl *> found;
      const auto look = [&](const NamedDecl *d) {
        const auto *f = dyn_cast_or_null<FunctionDecl>(d);
        const auto op = f ? f->getOverloadedOperator() : OO_None;
        if (op != OO_Less && op != OO_Spaceship)
          return;
        const auto *m = dyn_cast<CXXMethodDecl>(f);
        if ((m && !m->isConst()) || f->getNumParams() != (m ? 1U : 2U) ||
            !llvm::all_of(f->parameters(), [&](const ParmVarDecl *p) {
              return same_type(p->getType().getNonReferenceType(), t) && !mutable_target(p->getType());
            }))
          return;
        found.push_back(f);
      };
      for (const auto op : {OO_Less, OO_Spaceship})
      {
        const auto name = m_ctx.DeclarationNames.getCXXOperatorName(op);
        llvm::for_each(user->lookup(name), look);
        llvm::for_each(user->getDeclContext()->getRedeclContext()->lookup(name), look);
      }
      for (const FriendDecl *d : user->friends())
        look(d->getFriendDecl());
      return !found.empty() && llvm::all_of(found, [&](const FunctionDecl *f) { return relied_on(f); });
    }

    // Maps and sets make their elements from what they are given. True if that is known to be right.
    auto Checker::check_table_call(const CXXRecordDecl *r, const std::string &name, ArrayRef<const Expr *> args,
                                   const Expr *at) -> bool
    {
      const auto refuse = [&](const std::string &why) {
        m_unit.error(at->getExprLoc(), "unknown-library",
                     "this way to call '" + r->getQualifiedNameAsString() + "::" + name + "' cannot be checked. " +
                         why);
        return false;
      };
      args = args.take_while([](const Expr *a) { return !isa<CXXDefaultArgExpr>(a); });
      if (llvm::any_of(args, [](const Expr *a) { return is_position(a->getType()); }))
        return refuse("the validator has no rule for it with iterators");
      const auto bare = [](QualType t) { return t.getNonReferenceType().getCanonicalType().getUnqualifiedType(); };
      const auto elements = elements_of(r);
      // The library may turn one into the other by itself, without any code of this project.
      const auto becomes = [&](const Expr *a, QualType from, QualType to) {
        const auto text = [](QualType t) {
          const std::string n = std_name(record_of(t));
          return n == "basic_string" || n == "basic_string_view";
        };
        from = bare(from);
        to = bare(to);
        if (from == to || (from->isArithmeticType() && to->isArithmeticType()))
          return true;
        // A view of a string would be a borrow that nobody sees.
        const bool view = std_name(record_of(to)) == "basic_string_view";
        return text(to) && ((text(from) && !view) || isa<StringLiteral>(a->IgnoreParenImpCasts()));
      };
      const std::string plain = "Give it exactly what it holds, as in m.insert({key, value})";
      if (name == "insert")
      {
        if (args.size() != 1)
          return refuse(plain);
        const QualType value = type_in(r, "value_type");
        const QualType from = bare(args[0]->getType());
        if (!is_map(std_name(r)) || from == bare(value))
          return becomes(args[0], from, value) || refuse(plain);
        const CXXRecordDecl *pair = record_of(from);
        if (std_name(pair) != "pair")
          return refuse(plain);
        const auto has = type_args(pair);
        return (becomes(args[0], has[0], elements[0]) && becomes(args[0], has[1], elements[1])) || refuse(plain);
      }
      if (name == "emplace" || name == "try_emplace" || name == "insert_or_assign")
      {
        const size_t wants = elements.size();
        if (args.size() != wants && !(name == "try_emplace" && args.size() == 1))
          return refuse(plain);
        for (size_t i = 0; i < args.size(); ++i)
          if (!becomes(args[i], args[i]->getType(), elements[i]))
            return refuse(plain);
      }
      return true;
    }

    // What a library object made from, or assigned from, `args` goes on to hold.
    auto Checker::taken_by(const CXXRecordDecl *r, ArrayRef<const Expr *> args, std::vector<Result> &values) -> Ids
    {
      const QualType r_type = m_ctx.getCanonicalTagType(r);
      // The container keeps a copy of its allocator, not a reference to it.
      const auto is_allocator = [&](const Expr *e) {
        const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r);
        if (!spec || (std_name(r) != "vector" && std_name(r) != "basic_string"))
          return false;
        const auto &of = spec->getTemplateArgs();
        const unsigned last = of.size() - 1;
        return is_policy(r, last) && same_type(e->getType(), of[last].getAsType()) &&
               !same_type(of[0].getAsType(), of[last].getAsType());
      };
      eval_args(args, values);
      Ids all;
      for (size_t i = 0; i < args.size(); ++i)
      {
        if (isa<CXXDefaultArgExpr>(args[i]))
          continue;
        forbid_copy(args[i], values[i].value.slots);
        if (!slots_of(r_type).empty() && !is_allocator(args[i]) &&
            converts(args[i], r, std_name(r) == "pair" && args.size() == 2 ? static_cast<int>(i) : -1))
          add(all, borrow(values[i], false, args[i]->getExprLoc()));
        for (const auto &[_, ids] : load(values[i], args[i]->getExprLoc()).slots)
          add(all, ids);
      }
      return all;
    }

    // A global, or a static member.
    auto Checker::global_value(const VarDecl *v, SourceLocation loc) -> Result
    {
      m_unit.use_global(v, loc);
      if (v->getTLSKind() == VarDecl::TLS_None)
        return {{{}, fit({}, v->getType(), v->getType())}, {}, true, {}, {}, -1, false};
      // It is gone when its thread ends, and nobody knows when that is. So a borrow of it stays in here.
      const Root *root = new_root(v->getNameAsString(), v->getType(), false, loc);
      m_scopes.front().push_back(root);
      Result r;
      r.place = Place{root, false, {}};
      r.glvalue = true;
      r.value.slots = fit({}, v->getType(), v->getType());
      return r;
    }

    auto Checker::eval_construct(const CXXConstructExpr *e) -> Result
    {
      const CXXConstructorDecl *ctor = e->getConstructor();
      const CXXRecordDecl *r = record_of(e->getType());
      const auto args = ArrayRef<const Expr *>(e->getArgs(), e->getNumArgs());
      Result out;
      for (const auto &s : slots_of(e->getType()))
        out.value.slots[s];

      if (!check_type(e->getType(), e->getExprLoc()))
        return out;

      if (r && r->isLambda() && args.empty())
        use_lambda_type(e->getType());
      if (!ctor->isUserProvided() || is_modelled(r))
        check_caller(m_unit, ctor, args, e->getExprLoc());
      if (args.empty() && !e->requiresZeroInitialization() && !ctor->isUserProvided() && leaves_unset(e->getType()))
        m_unit.error(e->getExprLoc(), "uninitialized",
                     "this leaves a member without a value. Write {}, or give the member an initial value");
      if (ctor->isInheritingConstructor() || ctor->getInheritedConstructor())
      {
        unsupported(e, "an inherited constructor");
        return out;
      }

      // Copying or moving a whole value, when the compiler wrote the constructor or the model covers it.
      const bool simple = is_known(r) || !ctor->isUserProvided();
      if (simple && ctor->isCopyOrMoveConstructor() && !args.empty())
      {
        Result from = eval(args[0]);
        if (is_mutable_span(e->getType()) && args[0]->isLValue() && from.place)
        {
          out.value.slots[""] = reborrow(from, true, args[0]->getExprLoc());
          return out;
        }
        forbid_copy(args[0], from.value.slots);
        return {load(std::move(from), args[0]->getExprLoc()), {}, false, {}, {}, -1, false};
      }
      if (simple && args.empty())
        return out;

      if (is_modelled(r))
      {
        // A span of a fixed size made from something with another size.
        if (std_name(r) == "span")
          if (const auto *spec = dyn_cast<ClassTemplateSpecializationDecl>(r);
              spec && spec->getTemplateArgs()[1].getAsIntegral().getExtValue() != -1)
            m_unit.need_hardening(ctor, e->getExprLoc());
        handed(e->getType(), args, e->getExprLoc());
        if (const bool changes = is_mutable_span(e->getType());
            std_name(r) == "span" &&
            (changes || llvm::any_of(args, [](const Expr *a) { return is_mutable_span(a->getType()); })))
        {
          // Its elements have to be stored somewhere that the checker knows.
          const QualType from = args[0]->getType().getNonReferenceType();
          const CXXRecordDecl *c = record_of(from);
          const std::string n = std_name(c);
          if (args.size() != 1 ||
              !(from->isArrayType() || n == "vector" || n == "array" || n == "basic_string" || is_mutable_span(from)))
          {
            unsupported(e, "a span made from this");
            return out;
          }
          Result source = eval(args[0]);
          if (!source.glvalue)
          {
            unsupported(e, "a span made from this");
            return out;
          }
          // What a span leads to outlives a span that is about to go.
          if (is_mutable_span(from) && !args[0]->isLValue())
            out.value.slots[""] = all_of(load(source, args[0]->getExprLoc()).slots);
          else
            out.value.slots[""] = reborrow(source, changes, args[0]->getExprLoc());
          return out;
        }
        for (const Expr *a : args)
          if (out.value.slots.empty() && !slots_of(a->getType()).empty() && !a->getType()->isPointerType() &&
              !a->getType()->isArrayType() && !a->getType()->isNullPtrType() && !is_view(record_of(a->getType())) &&
              std_name(record_of(a->getType())) != "initializer_list")
            unsupported(e, "a conversion that forgets the borrows its argument holds");
        std::vector<Result> values;
        const Ids all = taken_by(r, args, values);
        if (std_name(r) == "vector" && args.size() > 1 && args[0]->getType()->isIntegralOrEnumerationType())
          forbid_copies(args[1], values[1].value.slots);
        out.value.full = is_smart(e->getType()) && args.size() == 1 && known_full(values[0]);
        for (auto &[_, ids] : out.value.slots)
          ids = all;
        return out;
      }
      Result made = eval_call(ctor, nullptr, false, args, e);
      made.glvalue = false;
      return made;
    }

    // `m_items(items)`, where `items` is a span parameter: the parameter is about to go, so its borrow moves on.
    auto Checker::take_span(const Expr *e) -> Result
    {
      const Expr *from = e->IgnoreParenImpCasts();
      if (const auto *c = dyn_cast<CXXConstructExpr>(from);
          c && c->getNumArgs() == 1 && c->getConstructor()->isCopyConstructor())
        from = c->getArg(0)->IgnoreParenImpCasts();
      const auto *name = dyn_cast<DeclRefExpr>(from);
      const auto *v = name ? dyn_cast<ParmVarDecl>(name->getDecl()) : nullptr;
      if (!v || !is_mutable_span(e->getType()) || !is_mutable_span(v->getType()) || v->getType()->isReferenceType() ||
          !m_vars.count(v))
        return eval(e);
      m_visited.insert(e);
      Result r = eval(name);
      if (!r.place)
        return r;
      const Place place = *r.place;
      Result out;
      out.value = load(std::move(r), name->getExprLoc());
      m_state.moved[place] = {name->getExprLoc()};
      return out;
    }

    auto borrows_by_name(QualType t, QualType moved, std::set<const Type *> &seen) -> bool;

    // Whether a field is, or holds, a way to something that its class does not own and that somebody could move from.
    // Characters and numbers are never moved from, so a view of a text is none.
    auto leads_away(QualType t, QualType moved, std::set<const Type *> &seen) -> bool
    {
      if (t->isReferenceType() || t->isPointerType())
        return !t->getPointeeType().isConstQualified() || !t->getPointeeType()->isArithmeticType();
      if (const auto *a = dyn_cast<ArrayType>(t.getCanonicalType().getTypePtr()))
        return leads_away(a->getElementType(), moved, seen);
      const CXXRecordDecl *r = record_of(t);
      if (!r || only_reads(t))
        return false;
      // What a view only shows cannot be moved from, but it may hold something that leads further.
      if (is_view(r) && !is_mutable_span(t))
        return leads_away(cast<ClassTemplateSpecializationDecl>(r)->getTemplateArgs()[0].getAsType(), moved, seen);
      if (is_view(r) || r->isLambda() || r->isUnion() || std_name(r) == "reference_wrapper")
        return true;
      if (in_std(r))
        return llvm::any_of(type_args(r), [&](QualType x) { return leads_away(x, moved, seen); });
      return borrows_by_name(t, moved, seen);
    }

    // Whether an object of type `t` holds a borrow that its class has a name for and that leads away, outside of any
    // `moved` in it.
    auto borrows_by_name(QualType t, QualType moved, std::set<const Type *> &seen) -> bool
    {
      t = t.getNonReferenceType().getCanonicalType().getUnqualifiedType();
      const CXXRecordDecl *r = record_of(t);
      if (!r || t == moved.getNonReferenceType().getCanonicalType().getUnqualifiedType() ||
          !seen.insert(t.getTypePtr()).second)
        return false;
      if (!lifetimes_of(r).empty())
      {
        r = r->getDefinition();
        if (!r || r->isUnion() ||
            llvm::any_of(r->bases(), [&](const CXXBaseSpecifier &b) { return leads_away(b.getType(), moved, seen); }) ||
            llvm::any_of(r->fields(), [&](const FieldDecl *f) { return leads_away(f->getType(), moved, seen); }))
          return true;
      }
      return llvm::any_of(type_args(r), [&](QualType x) { return borrows_by_name(x, moved, seen); });
    }

    // Whether something that calls returned may belong to somebody else, although it says that it is a part of its
    // object. A guard of a mutex gives its value that way.
    auto may_lead_away(const Expr *e) -> bool
    {
      for (;;)
      {
        e = e->IgnoreParenImpCasts();
        const auto *u = dyn_cast<UnaryOperator>(e);
        if (const auto *m = dyn_cast<MemberExpr>(e))
          e = m->getBase();
        else if (const auto *a = dyn_cast<ArraySubscriptExpr>(e))
          e = a->getBase();
        else if (u && u->getOpcode() == UO_Deref)
          e = u->getSubExpr();
        else if (const auto *call = dyn_cast<CallExpr>(e))
        {
          std::vector<const Expr *> from(call->arg_begin(), call->arg_end());
          if (const auto *m = dyn_cast<CXXMemberCallExpr>(call))
            from.insert(from.begin(), object_of(m));
          const auto pointee = [](QualType t) { return t->isPointerType() ? t->getPointeeType() : t; };
          if (llvm::any_of(from, [&](const Expr *x) {
                std::set<const Type *> seen;
                return borrows_by_name(pointee(x->getType()), pointee(e->getType()), seen);
              }))
            return true;
          if (from.empty())
            return false;
          e = from[0]; // An element of this, or of what this gave.
        }
        else
          return false;
      }
    }

    auto Checker::eval_move(const Expr *arg, SourceLocation loc) -> Result
    {
      Result r = eval(arg);
      if ((r.place && is_elsewhere(*r.place)) || (r.upgrade && is_elsewhere(*r.upgrade)) ||
          llvm::any_of(r.value.outer, [&](int id) {
            return id >= 0 ? m_loans[id].captured || is_elsewhere(m_loans[id].place) : can_change({id});
          }))
      {
        m_unit.error(loc, "move-from-borrow",
                     "this would leave a hole in something that is owned elsewhere. Use std::exchange to leave a new "
                     "value there");
        return r;
      }
      if (!r.place && r.upgrade && !r.read_only && !r.must_be_static && !m_lambda && !may_lead_away(arg) &&
          !arg->getType().isConstQualified() && holds_itself(type_at(*r.upgrade)))
      {
        // An element of a container, as in std::move(v.back()). Until something removes it or the container gets a
        // new value, the whole container counts as moved from.
        const Place place = *r.upgrade;
        const Expr *from = arg->IgnoreParenImpCasts();
        while (const auto *m = dyn_cast<MemberExpr>(from))
          from = m->getBase()->IgnoreParenImpCasts();
        const auto *call = dyn_cast<CXXMemberCallExpr>(from);
        bool last = call && call->getMethodDecl() && in_std(call->getMethodDecl()) &&
                    call->getMethodDecl()->getNameAsString() == "back";
        if (last)
        {
          // Of this container itself, and not of another one inside it, as in v[0].back().
          const Expr *part = object_of(call)->IgnoreParenImpCasts();
          const Expr *named = part;
          while (const auto *m = dyn_cast<MemberExpr>(part))
            part = m->getBase()->IgnoreParenImpCasts();
          last = false;
          if (isa<DeclRefExpr, CXXThisExpr>(part))
            if (const auto of = eval(named).place) // Only a name, so it does nothing else.
              last = within_place(*of, place) && within_place(place, *of);
        }
        make_mutable(r, loc);
        load(r, loc);
        Result out;
        out.glvalue = true;
        out.value.slots = r.value.slots;
        access(place, true, EndedBy::Move, loc);
        out.value.outer = {lend(place, true, loc)};
        m_state.moved[place] = {loc, last};
        return out;
      }
      if (!r.place && r.glvalue && !r.read_only && !arg->getType().isConstQualified())
      {
        // Moving out of what a call returned, as in std::move(result.unwrap()). When that is part of a local
        // variable, the whole variable counts as moved from.
        make_mutable(r, loc);
        std::set<const Root *> owners;
        bool local = !r.value.outer.empty() && !may_lead_away(arg);
        for (const int id : r.value.outer)
          if (id < 0 || !m_loans[id].mut || m_loans[id].place.deref || !m_loans[id].place.root->can_move)
            local = false;
          else
            owners.insert(m_loans[id].place.root);
        if (local)
        {
          load(r, loc);
          for (const Root *root : owners)
          {
            access(Place{root, false, {}}, true, EndedBy::Move, loc);
            m_state.moved[Place{root, false, {}}] = {loc};
          }
          Result out;
          out.glvalue = true;
          out.value.slots = r.value.slots;
          for (const Root *root : owners)
            out.value.outer.insert(lend(Place{root, false, {}}, true, loc));
          return out;
        }
      }
      // What is borrowed mutably can be moved from, if it gets a new value before the borrow ends. A function that
      // is called on an object the caller gives up, as in std::move(x).f(), can keep what it takes.
      const auto *method = dyn_cast<CXXMethodDecl>(m_f);
      const bool given_up =
          r.place && r.place->root == m_this && !m_lambda && method && method->getRefQualifier() == RQ_RValue;
      const bool lent = r.place && r.place->deref && (r.place->root == m_this || !r.place->root->can_move) && !given_up;
      if (!r.place || (lent && (m_lambda || r.read_only || r.part || r.must_be_static)) ||
          (r.place->root == m_this && m_lambda))
      {
        m_unit.error(loc, "move-from-borrow",
                     "only a variable, a parameter or a member of one can be moved from. This would leave a "
                     "hole in something that is owned elsewhere" +
                         std::string(may_lead_away(arg) && !m_lambda
                                         ? ". Use std::exchange(x, {}), or take a reference first, as in `auto &x = "
                                           "*guard;`, move from that, and give it a new value"
                                         : ""));
        return r;
      }
      const Place place = *r.place;
      if (r.place->root->type.isConstQualified() || arg->getType().isConstQualified())
        m_unit.error(loc, "move-const", "'" + describe(place) + "' is const, so this would silently copy it");
      const bool full = known_full(r);
      load(r, loc);
      access(place, true, EndedBy::Move, loc);
      // A lent object can get its new value one field at a time.
      const CXXRecordDecl *type = user_class(arg->getType());
      if (lent && type && !type->isUnion() && type->getNumBases() == 0 && !type->isLambda())
        for (const FieldDecl *f : type->fields())
        {
          Place part = place;
          part.path.push_back(f);
          m_state.moved[part] = {loc};
        }
      else
        m_state.moved[place] = {loc};
      Result out;
      out.value.full = full;
      out.glvalue = true;
      out.value.slots = r.value.slots;
      // The storage is still this variable's, so a reference made from the result must not outlive it.
      out.value.outer = {lend(place, true, loc)};
      return out;
    }

    auto Checker::eval_operator(const CXXOperatorCallExpr *e) -> Result
    {
      const FunctionDecl *f = e->getDirectCallee();
      const auto args = ArrayRef<const Expr *>(e->getArgs(), e->getNumArgs());
      const auto *method = dyn_cast_or_null<CXXMethodDecl>(f);
      if (!f)
      {
        unsupported(e, "this operator");
        return {};
      }
      if (e->getOperator() == OO_Equal && std_name(record_of(args[0]->getType())) == "initializer_list")
      {
        unsupported(e, "changing a std::initializer_list");
        return {};
      }
      if (e->getOperator() == OO_Equal && method &&
          (!method->isUserProvided() ||
           (is_known(record_of(args[0]->getType())) && same_type(args[0]->getType(), args[1]->getType()))))
      {
        // Whole-value assignment. C++17 evaluates the right side first.
        Result from = eval(args[1]);
        forbid_copy(args[1], from.value.slots);
        const Value v = load(from, args[1]->getExprLoc());
        const Ids source = hold(from, args[1]);
        Result to = eval(args[0]);
        alive(source, e->getExprLoc());
        alive(v, e->getExprLoc());
        check_overlap(to, args[0], source, args[1]);
        assign(to, v, args[1]->getType(), e->getExprLoc(), args[0]->getType());
        to.upgrade.reset();
        return to;
      }
      if (const CXXRecordDecl *r = record_of(args[0]->getType());
          e->getOperator() == OO_Equal && method && is_modelled(r))
      {
        // A library object given a new value of another type, such as a string assigned a literal.
        handed(args[0]->getType(), args.drop_front(), e->getExprLoc());
        std::vector<Result> values;
        Value v{{}, {{"", taken_by(r, args[1], values)}}};
        v.full = is_smart(args[0]->getType()) && known_full(values[0]);
        const Ids from = hold(values[0], args[1]);
        Result to = eval(args[0]);
        alive(from, e->getExprLoc());
        alive(v, e->getExprLoc());
        check_overlap(to, args[0], from, args[1]);
        assign(to, v, args[1]->getType(), e->getExprLoc(), args[0]->getType());
        to.upgrade.reset();
        return to;
      }
      if (method && !method->isStatic())
        return eval_call(f, args[0], false, args.drop_front(), e);
      if (method) // A static operator() or operator[] of C++23. The object is only named.
      {
        eval(args[0]);
        return eval_call(f, nullptr, false, args.drop_front(), e);
      }
      return eval_call(f, nullptr, false, args, e);
    }

    // Arguments run in an order C++ does not specify.
    auto Checker::eval_args(ArrayRef<const Expr *> exprs, std::vector<Result> &out) -> void
    {
      if (exprs.empty())
        return;
      unordered(exprs.size(), exprs[0], [&](size_t i) {
        Result r = eval(exprs[i]);
        if (!r.glvalue)
          r.value = load(r, exprs[i]->getExprLoc());
        out.push_back(std::move(r));
      });
    }

    // ---- The standard library ---------------------------------------------------------------------

    // Streams copy what goes in and out, so they hold no borrows. What this does not list is refused: formatting such
    // as std::hex and width() changes std::cout for every thread, and rdbuf() and tie() hand out pointers.
    auto Checker::eval_stream(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                              const Expr *at, Result out) -> Result
    {
      const auto loc = at->getExprLoc();
      const auto refuse = [&](const std::string &why) {
        m_unit.error(loc, "unknown-library", "'" + f->getQualifiedNameAsString() + "' cannot be used here. " + why);
        return out;
      };
      args = args.take_while([](const Expr *a) { return !isa<CXXDefaultArgExpr>(a); });
      std::string name = f->getNameAsString();
      if (isa<CXXConversionDecl>(f))
        name = f->getReturnType()->isBooleanType() ? "operator bool" : "";
      const auto *method = dyn_cast<CXXMethodDecl>(f);
      const auto text = [](const Expr *a) {
        const std::string n = std_name(record_of(a->getType()));
        return n == "basic_string" || n == "basic_string_view";
      };
      const auto letters = [](const Expr *a) {
        const QualType t = a->getType();
        return (t->isPointerType() || t->isArrayType()) &&
               (t->isPointerType() ? t->getPointeeType() : t->getAsArrayTypeUnsafe()->getElementType())
                   ->isAnyCharacterType();
      };
      const auto number = [](const Expr *a) { return a->getType().getCanonicalType()->isArithmeticType(); };

      if (!method)
      {
        if (args.empty() || !is_stream(record_of(args[0]->getType())) ||
            !f->getParamDecl(0)->getType()->isLValueReferenceType())
          return refuse("Give the stream a name first, and use << or >> on that");
        const std::string given = args.size() > 1 ? std_name(record_of(args[1]->getType())) : "";
        const bool writes = name == "operator<<" && args.size() == 2 &&
                            (number(args[1]) || text(args[1]) || letters(args[1]) || given == "filesystem::path" ||
                             given == "error_code");
        const bool reads = name == "operator>>" && args.size() == 2 && (number(args[1]) || given == "basic_string");
        const bool line = name == "getline" && args.size() >= 2 && given == "basic_string";
        if (!writes && !reads && !line)
          return refuse("the validator only knows <<, >> and getline with numbers and text");
        if (writes && letters(args[1]))
          forbid_strings(args.drop_front(), loc);
      }
      else
      {
        QualType type = object->IgnoreParenImpCasts()->getType();
        if (type->isPointerType())
          type = type->getPointeeType();
        const CXXRecordDecl *r = record_of(type);
        if (!is_stream(r))
          r = record_of(object->getType()->isPointerType() ? object->getType()->getPointeeType() : object->getType());
        // std::cout is one of these.
        const bool anyone = !is_stream(r) || std_name(r) == "basic_ostream";
        if (name == "operator<<" || name == "operator>>")
        {
          if (args.size() != 1)
            return refuse("");
          const auto *named = dyn_cast<DeclRefExpr>(args[0]->IgnoreParenImpCasts());
          const auto *what = named ? dyn_cast<FunctionDecl>(named->getDecl()) : nullptr;
          if (what && in_std(what) && listed(Names::Manipulator, what->getNameAsString()))
            args = {};
          else if (!number(args[0]))
            return refuse(
                "the validator only knows << and >> with numbers and text, std::endl, std::flush, std::ends and "
                "std::ws. Use std::format for other formats");
        }
        else if (listed(Names::StreamState, name))
        {
          if (anyone)
            return refuse("The stream may be std::cout, and another thread could be writing to it");
        }
        else if (name == "seekg" || name == "seekp")
        {
          // A number becomes a position. Any position is fine, and a wrong one makes the stream fail.
          if (anyone || !llvm::all_of(args, [](const Expr *a) {
                return a->IgnoreUnlessSpelledInSource()->getType()->isIntegralOrEnumerationType();
              }))
            return refuse("the validator does not know this way to call it");
          for (const Expr *a : args)
            rvalue(a->IgnoreUnlessSpelledInSource());
          args = {};
        }
        else if (listed(Names::OwnStreamOnly, name))
        {
          if (!owns_stream(r) || llvm::any_of(args, [&](const Expr *a) {
                return !text(a) && !letters(a) && !a->getType()->isIntegralOrEnumerationType() &&
                       std_name(record_of(a->getType())) != "filesystem::path";
              }))
            return refuse("the validator does not know this way to call it");
          if (llvm::any_of(args, letters))
            forbid_strings(args.take_front(1), loc);
        }
        else if ((!listed(Names::WritesStream, name) && !listed(Names::ReadsStream, name)) ||
                 !llvm::all_of(args, [](const Expr *a) { return a->getType()->isIntegralOrEnumerationType(); }))
          return refuse("the validator does not know what it does");
      }

      Signature sig = signature_of(f, f);
      if (!method)
      {
        // Always the stream itself.
        sig.problem.clear();
        sig.result.outer = sig.params[0].outer;
      }
      std::vector<QualType> types;
      for (const ParmVarDecl *p : f->parameters())
        types.push_back(p->getType());
      return pass(sig, types, f->getReturnType(), method, object, arrow, args, at, std::move(out));
    }

    // std::from_chars(s.data(), s.data() + s.size(), number), where only the error is used.
    auto Checker::eval_from_chars(ArrayRef<const Expr *> args, const Expr *at, Result out) -> Result
    {
      const auto loc = at->getExprLoc();
      const auto refuse = [&](const std::string &why) {
        m_unit.error(loc, "unknown-library", "'std::from_chars' cannot be checked here, because " + why);
        return out;
      };
      // The string that `e` calls `name` on.
      const auto text_of = [](const Expr *e, StringRef name) -> const DeclRefExpr * {
        const auto *c = dyn_cast<CXXMemberCallExpr>(e->IgnoreParenImpCasts());
        const CXXMethodDecl *m = c ? c->getMethodDecl() : nullptr;
        if (!m || !in_std(m) || !m->getDeclName().isIdentifier() || m->getName() != name || c->getNumArgs() != 0)
          return nullptr;
        const auto *ref = dyn_cast<DeclRefExpr>(object_of(c)->IgnoreParenImpCasts());
        return ref && isa<VarDecl>(ref->getDecl()) && is_text(ref->getType()) ? ref : nullptr;
      };
      const auto *sum = args.size() >= 3 ? dyn_cast<BinaryOperator>(args[1]->IgnoreParenImpCasts()) : nullptr;
      const DeclRefExpr *text = sum && sum->getOpcode() == BO_Add ? text_of(args[0], "data") : nullptr;
      const DeclRefExpr *start = text ? text_of(sum->getLHS(), "data") : nullptr;
      const DeclRefExpr *size = text ? text_of(sum->getRHS(), "size") : nullptr;
      if (text && !size)
        size = text_of(sum->getRHS(), "length");
      if (!start || !size || start->getDecl() != text->getDecl() || size->getDecl() != text->getDecl())
        return refuse("it reads from one pointer to another. It is only known with s.data() and s.data() + s.size() of "
                      "one string that has a name");
      args = args.take_while([](const Expr *a) { return !isa<CXXDefaultArgExpr>(a); });
      Expr::EvalResult base;
      if (args.size() > 4 || (args.size() == 4 && !args[3]->EvaluateAsInt(base, m_ctx)) ||
          (args.size() == 4 && args[3]->getType()->isIntegerType() &&
           (base.Val.getInt() < 2 || base.Val.getInt() > 36)))
        return refuse("the base has to be a constant from 2 to 36");
      if (m_alone != at && m_parsed != at)
        return refuse("its result holds a pointer into the string. Use the error directly, as in "
                      "if (std::from_chars(...).ec == std::errc())");
      for (const Expr *e :
           {args[0], args[1], static_cast<const Expr *>(sum->getLHS()), static_cast<const Expr *>(sum->getRHS())})
        m_visited.insert(e->IgnoreParenImpCasts());
      std::vector<Result> values;
      eval_args({text, args[2]}, values);
      const int outer_call = std::exchange(m_call, m_calls);
      ++m_calls;
      const Ids read = borrow(values[0], false, loc);
      const Value inside = load(values[0], loc);
      const Ids written = borrow(values[1], true, args[2]->getExprLoc());
      alive(read, loc);
      alive(inside, loc);
      alive(written, loc);
      m_call = outer_call;
      return out;
    }

    // std::erase_if(container, lambda)
    auto Checker::erase_if(ArrayRef<const Expr *> args, const Expr *at, Result out) -> Result
    {
      const auto loc = at->getExprLoc();
      const auto refuse = [&](const std::string &why) {
        m_unit.error(loc, "unknown-library", "'std::erase_if' cannot be checked here, because " + why);
        return out;
      };
      const CXXRecordDecl *r = record_of(args[0]->getType());
      const std::string name = std_name(r);
      if (!check_type(args[0]->getType(), loc))
        return out;
      if (name != "vector" && name != "basic_string" && !is_table(r))
        return refuse("the validator does not know this container");
      const QualType element = type_in(cast<ClassTemplateSpecializationDecl>(r), "value_type");
      if (element.isNull())
        return refuse("the validator does not know this container");
      if (const std::string why = calls_for_each(args[1], element, 1); !why.empty())
        return refuse(why);
      const CXXRecordDecl *closure = record_of(args[1]->getType());
      const CXXMethodDecl *op = closure->getLambdaCallOperator();
      if (closure->isGenericLambda() || mutable_target(op->getParamDecl(0)->getType()))
        return refuse("the lambda could change an element. Give it a const reference");

      std::vector<Result> values;
      eval_args(args, values);
      if (can_change(all_of(values[1].value.slots)))
        return refuse("the lambda changes something that it captured");
      const int outer_call = std::exchange(m_call, m_calls);
      ++m_calls;
      const Ids whole = borrow(values[0], true, args[0]->getExprLoc());
      if (values[1].glvalue)
        alive(borrow(values[1], false, args[1]->getExprLoc()), loc);
      alive(values[1].value, loc);
      alive(whole, loc);
      m_call = outer_call;
      return out;
    }

    auto Checker::eval_std(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                           const Expr *at) -> Result
    {
      const auto loc = at->getExprLoc();
      Result out;
      out.glvalue = at->isGLValue();
      for (const auto &s : slots_of(at->getType()))
        out.value.slots[s];

      const auto unknown = [&] { return eval_library(f, object, arrow, args, at); };
      if ((object && is_stream(record_of(object->IgnoreParenImpCasts()->getType()->isPointerType()
                                             ? object->IgnoreParenImpCasts()->getType()->getPointeeType()
                                             : object->IgnoreParenImpCasts()->getType()))) ||
          (object && in_std(cast<CXXMethodDecl>(f)->getParent()) &&
           StringRef(std_name(cast<CXXMethodDecl>(f)->getParent())).starts_with("basic_ios")) ||
          llvm::any_of(args, [](const Expr *a) { return is_stream(record_of(a->getType())); }))
        return eval_stream(f, object, arrow, args, at, std::move(out));

      if (const auto *m = dyn_cast<CXXMethodDecl>(f);
          m && m->isStatic() && std_name(m->getParent()) == "source_location")
        return out;
      if (!object)
      {
        const auto ordering = [](const Expr *a) {
          return StringRef(std_name(record_of(a->getType()))).ends_with("_ordering");
        };
        if (llvm::any_of(args, ordering))
        {
          for (const Expr *a : args)
            if (ordering(a)) // Anything else is a literal 0.
              rvalue(a);
          return out;
        }
        const std::string name = f->getNameAsString();
        // Free functions: comparisons and make_unique.
        const bool compares = listed(Names::Comparison, name);
        const bool makes = name == "make_unique" || name == "make_shared";
        const bool clamps = name == "clamp" && args.size() == 3;
        if (clamps && !in_order(args[1], args[2], m_ctx))
        {
          m_unit.error(
              loc, "unknown-library",
              "nothing checks that the lower limit of std::clamp is not above the upper one. Use constants, or "
              "std::min(std::max(x, low), high)");
          return out;
        }
        if ((((name == "min" || name == "max") && args.size() == 2) || clamps) && at->isGLValue())
        {
          std::vector<Result> values;
          eval_args(args, values);
          for (size_t i = 0; i < args.size(); ++i)
          {
            const Slots slots = values[i].value.slots;
            add(out.value.outer, borrow(values[i], false, args[i]->getExprLoc()));
            for (auto &[slot, ids] : out.value.slots)
              add(ids, all_of(slots));
          }
          out.read_only = true;
          return out;
        }
        // std::tie(a, b) < std::tie(c, d) only reads them. The tuples hold references, and nobody else sees those.
        if (compares && args.size() == 2 && named_call(args[0], "tie") && named_call(args[1], "tie"))
        {
          std::vector<const Expr *> parts;
          for (const Expr *a : args)
            parts.insert(parts.end(), named_call(a, "tie")->arg_begin(), named_call(a, "tie")->arg_end());
          if (llvm::all_of(parts,
                           [](const Expr *a) { return a->getType()->isArithmeticType() || is_text(a->getType()); }))
          {
            m_visited.insert(named_call(args[0], "tie"));
            m_visited.insert(named_call(args[1], "tie"));
            std::vector<Result> values;
            eval_args(parts, values);
            for (size_t i = 0; i < parts.size(); ++i)
              load(values[i], parts[i]->getExprLoc());
            return out;
          }
        }
        if (name == "from_chars")
          return eval_from_chars(args, at, std::move(out));
        if (name == "erase_if" && args.size() == 2)
          return erase_if(args, at, std::move(out));
        if (name == "swap" && args.size() == 2 && at->getType()->isVoidType() &&
            same_type(args[0]->getType(), args[1]->getType()) && slots_of(args[0]->getType()).empty() &&
            (args[0]->getType()->isArithmeticType() || is_modelled(record_of(args[0]->getType()))))
        {
          bool own = true;
          each_held(args[0]->getType(), [&](QualType x) { own &= user_class(x) == nullptr; });
          if (own)
          {
            std::vector<Result> values;
            eval_args(args, values);
            for (const Result &v : values)
              alive(v.value.outer, loc);
            // Two elements of one container, or even the same one twice, change it once.
            const auto &a = values[0].upgrade;
            const auto &b = values[1].upgrade;
            if (a && b && !(*a < *b) && !(*b < *a) && values[0].read_only == values[1].read_only)
              values.pop_back();
            const int outer_call = std::exchange(m_call, m_calls);
            ++m_calls;
            std::vector<Ids> held;
            for (size_t i = 0; i < values.size(); ++i)
              held.push_back(borrow(values[i], true, args[i]->getExprLoc()));
            for (const Ids &ids : held)
              alive(ids, loc);
            m_call = outer_call;
            return out;
          }
        }
        if (!makes && !compares)
          return unknown();
        for (const Expr *a : args)
          if (const CXXRecordDecl *r = record_of(a->getType()); compares && r && !is_modelled(r))
            return unknown();
        if (compares)
          for (const Expr *a : args)
            if (record_of(a->getType()))
            {
              forbid_strings(args, loc);
              break;
            }
        if (makes && (!check_type(at->getType(), loc) || !slots_of(at->getType()).empty()))
        {
          if (!slots_of(at->getType()).empty())
            unsupported(at, name + " of a type that holds borrows");
          return out;
        }
        if (makes && !args.empty())
        {
          const auto *made = cast<ClassTemplateSpecializationDecl>(record_of(at->getType()));
          made_in_place(f, made->getTemplateArgs()[0].getAsType(), args, at);
        }
        std::vector<Result> values;
        eval_args(args, values);
        for (size_t i = 0; i < args.size(); ++i)
          load(values[i], args[i]->getExprLoc());
        out.value.full = makes;
        return out;
      }

      // Library classes inherit their methods from bases, so go by the type of the object itself.
      const Expr *written = object->IgnoreParenImpCasts();
      QualType type = written->getType();
      if (arrow && type->isPointerType())
        type = type->getPointeeType();
      if (const CXXRecordDecl *r = record_of(type); !r || !is_modelled(r))
        type = object->getType();
      const CXXRecordDecl *r = record_of(type);
      const std::string cls = std_name(r);
      std::string name = f->getNameAsString();
      if (isa<CXXConversionDecl>(f))
        name = f->getReturnType()->isBooleanType() ? "operator bool" : "operator basic_string_view";
      const MemberRow *model = member_row(cls, name);
      if (!check_type(type, loc))
        return out;
      if (!model)
        return unknown();

      if (cls == "basic_string" || cls == "basic_string_view")
        forbid_strings(args, loc);
      if (name == "emplace_back")
      {
        const QualType element = elements_of(r)[0];
        if (!slots_of(element).empty() && (args.size() != 1 || !same_type(args[0]->getType(), element)))
        {
          unsupported(at, "emplace_back of a type that holds borrows");
          return out;
        }
        made_in_place(f, element, args, at);
      }
      else if (cls == "vector")
        handed(type, args, loc);
      if (is_table(r) && !check_table_call(r, name, args, at))
        return out;
      if (cls == "optional" && name == "value_or")
        handed(elements_of(r)[0], args, loc);
      const bool smart = cls == "unique_ptr" || cls == "shared_ptr";
      if (smart && name == "reset" && !args.empty() && !isa<CXXDefaultArgExpr>(args[0]) && !is_null(args[0]))
        m_unit.error(loc, "raw-pointer", "nothing says who owns this pointer. Assign a " + cls + " instead");

      const auto *method = cast<CXXMethodDecl>(f);
      std::vector<Result> values;
      Result self;
      std::vector<const Expr *> all = {object};
      all.insert(all.end(), args.begin(), args.end());
      unordered(
          all.size(), at,
          [&](size_t i) {
            Result v = i == 0 ? eval_object(object, arrow) : eval(all[i]);
            if (!v.glvalue)
              v.value = load(v, all[i]->getExprLoc());
            if (i == 0)
              self = std::move(v);
            else
              values.push_back(std::move(v));
          },
          order_of(at));

      if (cls == "vector" && args.size() > 1 && (name == "resize" || name == "assign"))
        forbid_copies(args[1], values[1].value.slots);
      if (cls == "optional" && name == "value_or" && !arrow)
        forbid_copy(object, self.value.slots);
      if (!is_table(r) && has_precondition(cls, name))
        m_unit.need_hardening(f, loc);
      if (smart && (name == "operator*" || name == "operator->") && !known_full(self))
      {
        m_unit.error(loc, "maybe-empty",
                     self.place ? "'" + describe(*self.place) +
                                      "' may be empty, and the library may not notice. Check it first, as in if (p)"
                                : ("this " + cls +
                                   " may be empty, and the library may not notice. Give it a name, as "
                                   "in const auto &p = ..., and check that first"));
        if (self.place)
          m_state.full.insert(*self.place); // Once is enough.
      }

      const int outer_call = m_call;
      m_call = m_calls++;
      std::vector<Value> held;
      for (size_t i = 0; i < args.size(); ++i)
      {
        // Everything in the model takes its arguments by value or by const reference.
        if (model->stores)
          forbid_copy(args[i], values[i].value.slots);
        Value v;
        if (values[i].glvalue)
          v.outer = borrow(values[i], false, args[i]->getExprLoc());
        v.slots = values[i].value.slots;
        held.push_back(std::move(v));
      }

      // These work on any object that was moved from, and leave nothing of it.
      if (self.place && !self.part &&
          (((cls == "vector" || cls == "basic_string" || is_table(r)) && name == "clear") ||
           ((cls == "optional" || smart) && name == "reset")))
        std::erase_if(m_state.moved, [&](const auto &m) { return within_place(m.first, *self.place); });
      if (self.place && !self.part && cls == "vector" && name == "pop_back")
        std::erase_if(m_state.moved, [&](const auto &m) {
          return m.second.last && within_place(m.first, *self.place) && within_place(*self.place, m.first);
        });

      // A span lets its elements be changed even when it is const itself.
      const bool wide = is_mutable_span(type);
      const bool part = wide && !out.glvalue && is_mutable_span(at->getType());
      const bool lookup = model->looks || (wide && !part && model->gives == Gives::Contents);
      const bool changes = part || (!method->isConst() && !model->looks);
      out.must_be_static = self.must_be_static;
      Value me;
      me.slots = self.value.slots;
      std::optional<Place> upgrade = self.upgrade;
      int upgrade_loan = self.upgrade_loan;
      const std::optional<Place> place = self.place;
      const Ids behind = leads_to(self);
      out.may_end_text = cls == "basic_string" && name == "operator[]" && !method->isConst();
      me.outer = borrow(self, changes, loc, wide, wide);
      if (wide)
        add(me.outer, behind);
      if (place && lookup)
      {
        upgrade = place;
        upgrade_loan = static_cast<int>(m_loans.size()) - 1;
      }
      for (const auto &v : held)
        alive(v, loc);
      alive(me, loc);
      m_call = outer_call;

      if (model->stores)
      {
        Ids ids;
        for (const auto &v : held)
          add(ids, all_of(v.slots));
        Slots s;
        for (const auto &n : slots_of(type))
          s[n] = ids;
        if (self.place)
          store(self.place->root, s, type);
        else
          store_through(self.value.outer, s, type, nullptr);
        for (const auto &n : slots_of(type))
          add(me.slots[n], ids);
      }

      const Ids inside = all_of(me.slots);
      if (part)
      {
        mark_mutable(me.outer);
        out.value.slots[""] = me.outer;
        return out;
      }
      switch (wide && lookup ? Gives::Self : model->gives)
      {
      case Gives::Nothing:
        break;
      case Gives::Self:
        if (out.glvalue || name == "operator->")
        {
          out.glvalue = true;
          out.value.outer = me.outer;
          QualType what = name == "operator->" ? f->getReturnType()->getPointeeType() : at->getType();
          out.value.slots.clear();
          for (const auto &s : slots_of(what))
            out.value.slots[s] = inside;
          if (changes)
            break;
          out.upgrade = upgrade;
          out.upgrade_loan = upgrade_loan;
          // A member of an object that is const counts as const too, unlike in C++.
          out.read_only = self.read_only || (!wide && type.isConstQualified()) || cls == "shared_ptr";
        }
        else
          for (auto &[_, ids] : out.value.slots)
          {
            ids = me.outer;
            add(ids, inside);
          }
        break;
      case Gives::Contents:
        if (out.glvalue)
        {
          out.value.outer = inside;
          out.read_only = true;
        }
        for (auto &[_, ids] : out.value.slots)
        {
          ids = inside;
          for (size_t i = 0; i < held.size(); ++i)
          {
            add(ids, all_of(held[i].slots));
            if (converts(args[i], r))
              add(ids, held[i].outer);
          }
        }
        break;
      }
      return out;
    }

    // ---- Calls ------------------------------------------------------------------------------------

    // Whether a hardened library stops the program if one of these has no such element. An array is another matter,
    // since some of its functions are not.
    auto checks_elements(const CXXRecordDecl *r) -> bool
    {
      return listed(Names::ChecksElements, std_name(r));
    }

    // Why a library function outside the model cannot be used by assuming the worst about it. Empty if it can.
    auto Checker::hidden_rule(const FunctionDecl *f, const Expr *object, ArrayRef<const Expr *> args, const Expr *at)
        -> std::string
    {
      const std::string name = f->getNameAsString();
      const std::string full = f->getQualifiedNameAsString();
      const auto *method = dyn_cast<CXXMethodDecl>(f);
      const bool is_ctor = isa<CXXConstructorDecl>(f);
      const QualType given = is_ctor ? at->getType() : f->getReturnType();
      const CXXRecordDecl *self = object ? record_of(object->IgnoreParenImpCasts()->getType()) : nullptr;
      if (object && (!self || !in_std(self)))
        self = record_of(object->getType());

      const StringRef n = name;
      if (full == "std::visit" || (n == "visit" && self && std_name(self) == "variant"))
        return "Auxid's match(variant, cases...) does the same and is checked";
      if (listed(Names::HiddenRule, name) || n.starts_with("emplace") || n.starts_with("destroy") ||
          n.starts_with("uninitialized_") || n.starts_with("start_lifetime") || n.ends_with("_for_overwrite") ||
          StringRef(full).contains("::ranges::") || f->isVariadic())
        return "it has rules its type does not show";
      // Only an array is known to check these in a hardened library.
      if (object && std_name(self) != "array" && !checks_elements(self) && listed(Names::UncheckedElement, name))
        return "nothing is known to check that there is such an element";
      if (is_ctor && cast<CXXConstructorDecl>(f)->isInheritingConstructor())
        return "it is an inherited constructor";

      if (name == "bit_cast")
        for (const QualType t : {given, args[0]->getType()})
        {
          // An enum without a type cannot hold every number, and a long double has unused bytes.
          const QualType c = t.getCanonicalType();
          const auto *e = c->getAs<EnumType>();
          if (!c->isArithmeticType() || c->isBooleanType() || (e && !e->getDecl()->getDefinitionOrSelf()->isFixed()) ||
              c->isSpecificBuiltinType(BuiltinType::LongDouble))
            return "only numbers can be reinterpreted";
        }

      // The order of an atomic operation. Some are not allowed, and nothing checks that.
      std::vector<std::string> orders;
      for (size_t i = 0; i < args.size(); ++i)
        if (const auto *e = args[i]->getType()->getAsCanonical<EnumType>();
            e && e->getDecl()->getNameAsString() == "memory_order")
        {
          Expr::EvalResult v;
          if (args[i]->isValueDependent() || !args[i]->EvaluateAsInt(v, m_ctx))
            return "the memory order is not a constant";
          orders.push_back(std::to_string(v.Val.getInt().getExtValue())); // relaxed, consume, acquire, release, ...
        }
      const auto bad_order = [&](const std::set<std::string> &bad) {
        return !orders.empty() && bad.count(orders.back()) != 0;
      };
      const bool swaps = n.starts_with("compare_exchange");
      if (((name == "load" || name == "wait" || name == "test" || (swaps && orders.size() > 1)) &&
           bad_order({"3", "4"})) ||
          ((name == "store" || name == "clear") && bad_order({"1", "2", "4"})))
        return "this memory order is not allowed here";

      if (is_mutable_span(given) || (object && is_mutable_span(object->IgnoreParenImpCasts()->getType())) ||
          llvm::any_of(args, [](const Expr *a) { return is_mutable_span(a->getType()); }))
        return "it uses a span that can change something";
      if (given->isRValueReferenceType())
        return "it returns an rvalue reference";
      if (given->isPointerType() && given->getPointeeType()->isFunctionType())
        return "it returns a function";
      bool changes = method && object && !method->isConst();
      for (const ParmVarDecl *p : f->parameters())
        changes |= mutable_target(p->getType());
      if (!is_ctor && !changes && (mutable_target(given) || (holds_raw(given) && !slots_of(given).empty())))
        return "it gives a way to change something that was only lent for reading";

      // What the library would build or convert, by code that nobody has looked at.
      std::vector<QualType> made = {given.getNonReferenceType().getCanonicalType().getUnqualifiedType()};
      if (object)
        made.push_back(object->getType()->isPointerType() ? object->getType()->getPointeeType() : object->getType());
      for (size_t i = 0; i < args.size() && i < f->getNumParams(); ++i)
        if (mutable_target(f->getParamDecl(i)->getType()) && args[i]->isLValue())
          made.push_back(args[i]->getType().getCanonicalType().getUnqualifiedType());
      std::vector<QualType> parts;
      bool risky = false;
      bool strings = false;
      for (const QualType m : made)
      {
        parts.push_back(m);
        if (record_of(m) && in_std(record_of(m)))
          for (const QualType e : elements_of(record_of(m)))
            parts.push_back(e);
        each_held(m, [&](QualType x) {
          risky |= user_class(x) != nullptr || is_smart(x);
          const std::string c = std_name(record_of(x));
          strings |= c == "basic_string" || c == "basic_string_view" || c == "filesystem::path";
        });
      }
      const bool compares = f->isOverloadedOperator() && (n.starts_with("operator<") || n.starts_with("operator>") ||
                                                          n == "operator==" || n == "operator!=");
      for (size_t i = 0; i < args.size(); ++i)
      {
        const Expr *a = args[i];
        if (isa<CXXDefaultArgExpr>(a))
          continue;
        const QualType t = a->getType().getCanonicalType().getUnqualifiedType();
        const Expr *plain = a->IgnoreParenImpCasts();
        const auto *call = dyn_cast<CXXMemberCallExpr>(plain);
        const bool literal =
            isa<StringLiteral>(plain) || (call && call->getMethodDecl() && in_std(call->getMethodDecl()) &&
                                          call->getMethodDecl()->getNameAsString() == "c_str");
        if (t->isPointerType() || t->isArrayType())
        {
          if (!literal)
            return "it takes a pointer";
          if (i + 1 < args.size() && !isa<CXXDefaultArgExpr>(args[i + 1]) && args[i + 1]->getType()->isIntegerType())
            return "nothing checks that the pointer has this many elements";
          if (!strings)
            return "it takes a pointer";
          continue;
        }
        if (t->isNullPtrType() && (strings || !risky))
          return "it takes a null pointer";
        if (t->isNullPtrType())
          continue; // An empty unique_ptr.
        const CXXRecordDecl *r = record_of(t);
        if (r && !in_std(r) && (r->isLambda() || llvm::any_of(r->methods(), [](const CXXMethodDecl *m) {
                                  return m->getOverloadedOperator() == OO_Call;
                                })))
          return "it would call something that it is given";
        bool users = false;
        bool pointers = false;
        each_held(t, [&](QualType x) {
          users |= user_class(x) != nullptr;
          pointers |= x->isPointerType();
        });
        if (compares && users)
          return "it would compare objects of this project's classes";
        const bool same = llvm::any_of(parts, [&](QualType x) { return m_ctx.hasSameUnqualifiedType(x, t); });
        if (!same && !listed(Names::ConvertsNothing, name) && (risky || users || (strings && pointers)))
          return "it would convert what it is given";
      }
      return {};
    }

    // A library function outside the model. Its body is trusted, like all of the library. What it does with
    // borrows is not known, so assume the worst that its type allows: the result borrows from every argument, and
    // whatever it can change may have changed, and may go on to hold what the other arguments hold.
    auto Checker::eval_library(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                               const Expr *at) -> Result
    {
      const auto loc = at->getExprLoc();
      const bool is_ctor = isa<CXXConstructorDecl>(f);
      Result out;
      out.glvalue = at->isGLValue();
      for (const auto &s : slots_of(at->getType()))
        out.value.slots[s];
      if (const auto *m = dyn_cast<CXXMethodDecl>(f); m && is_exception(m->getParent()))
      {
        m_unit.error(loc, "exception",
                     "'" + m->getParent()->getQualifiedNameAsString() +
                         "' is made to be thrown, and Strict code may not throw");
        std::vector<Result> values;
        eval_args(args, values);
        return out;
      }
      if (const std::string why = hidden_rule(f, object, args, at); !why.empty())
      {
        m_unit.error(loc, "unknown-library",
                     "'" + f->getQualifiedNameAsString() +
                         "' is not in the validator's model of the standard library, and " + why +
                         ". Call it from a trusted block");
        return out;
      }
      m_unit.need_library_arithmetic(f, loc);
      if (!at->getType()->isVoidType() && !check_type(at->getType(), loc))
        return out;

      std::vector<const Expr *> all;
      if (object)
        all.push_back(object);
      for (const Expr *a : args)
        all.push_back(a);
      for (const Expr *a : all)
        if (!isa<StringLiteral>(a->IgnoreParenImpCasts()) && !isa<CXXDefaultArgExpr>(a) &&
            !check_type(a->getType(), loc))
          return out;
      std::vector<Result> values(all.size());
      if (!all.empty())
        unordered(
            all.size(), at,
            [&](size_t i) {
              Result v;
              if (!isa<CXXDefaultArgExpr>(all[i]))
                v = object && i == 0 ? eval_object(object, arrow) : eval(all[i]);
              if (!v.glvalue)
                v.value = load(v, all[i]->getExprLoc());
              values[i] = std::move(v);
            },
            order_of(at));

      const size_t shift = object ? 1 : 0;
      const auto *method = dyn_cast<CXXMethodDecl>(f);
      const auto by_ref = [&](size_t i) {
        return (object && i == 0) ||
               (i - shift < f->getNumParams() && f->getParamDecl(i - shift)->getType()->isReferenceType());
      };
      const CXXRecordDecl *owner = object ? record_of(object->IgnoreParenImpCasts()->getType()) : nullptr;
      const bool in_array = std_name(owner) == "array" || checks_elements(owner);
      if (checks_elements(owner) && StringRef(f->getNameAsString()).starts_with("pop"))
        m_unit.need_hardening(f, loc);
      const bool element = out.glvalue && ((in_array && listed(Names::LooksUp, f->getNameAsString())) ||
                                           (!object && f->getNameAsString() == "get"));
      const bool prints = !object && listed(Names::Printing, f->getNameAsString());
      const auto changes = [&](size_t i) {
        if (element)
          return false;
        if (prints && !user_class(all[i]->getType().getNonReferenceType()))
          return false; // Takes `Args &&`, and only reads them.
        return object && i == 0
                   ? !method->isConst()
                   : i - shift < f->getNumParams() && mutable_target(f->getParamDecl(i - shift)->getType());
      };
      if (in_array && element)
        m_unit.need_hardening(f, loc);

      std::optional<Place> upgrade;
      int upgrade_loan = -1;
      const int outer_call = m_call;
      m_call = m_calls++;
      std::vector<Value> held;
      bool plain = !out.glvalue && out.value.slots.empty();
      for (size_t i = 0; i < all.size(); ++i)
      {
        Value v;
        if (!isa<CXXDefaultArgExpr>(all[i]))
        {
          forbid_copy(all[i], values[i].value.slots);
          if (by_ref(i) && values[i].glvalue)
          {
            if (element && i == 0)
            {
              upgrade = values[i].upgrade;
              upgrade_loan = values[i].upgrade_loan;
            }
            v.outer = borrow(values[i], changes(i), all[i]->getExprLoc());
            if (element && i == 0 && values[i].place)
            {
              upgrade = values[i].place;
              upgrade_loan = static_cast<int>(m_loans.size()) - 1;
            }
            plain &= !changes(i) && !record_of(all[i]->getType());
          }
          out.must_be_static |= values[i].must_be_static;
        }
        v.slots = values[i].value.slots;
        plain &= v.slots.empty() && !record_of(all[i]->getType());
        held.push_back(std::move(v));
      }
      for (const auto &v : held)
        alive(v, loc);
      m_call = outer_call;

      const auto taken = [&](size_t i, QualType into) {
        Ids ids = all_of(held[i].slots);
        if (const CXXRecordDecl *r = record_of(into); r ? converts(all[i], r) : !slots_of(into).empty())
          add(ids, held[i].outer);
        return ids;
      };
      for (size_t i = 0; i < all.size(); ++i)
      {
        QualType t = all[i]->getType().getNonReferenceType();
        if (object && i == 0 && t->isPointerType())
          t = t->getPointeeType();
        const auto slots = slots_of(t);
        if (!changes(i) || slots.empty() || isa<CXXDefaultArgExpr>(all[i]))
          continue;
        Ids ids = all_of(held[i].slots);
        for (size_t k = 0; k < all.size(); ++k)
          if (k != i)
            add(ids, taken(k, t));
        Slots kept;
        for (const auto &n : slots)
          kept[n] = ids;
        if (!values[i].place)
          store_through(values[i].value.outer, kept, t, nullptr);
        else if (values[i].field_slots.empty())
          store(values[i].place->root, kept, t);
        else
          store_field(values[i].place->root, values[i].field_slots, kept);
        held[i].slots = kept;
      }

      Ids everything;
      for (size_t i = 0; i < all.size(); ++i)
      {
        add(everything, is_ctor ? taken(i, at->getType()) : all_of(held[i].slots));
        if (!is_ctor)
          add(everything, held[i].outer);
      }
      if (out.glvalue)
      {
        out.value.outer = everything;
        out.read_only = at->getType().isConstQualified();
        if (element)
        {
          out.upgrade = upgrade;
          out.upgrade_loan = upgrade_loan;
          out.read_only |= values[0].read_only;
        }
      }
      for (auto &[_, ids] : out.value.slots)
        ids = element ? all_of(held[0].slots) : everything;
      m_unit.results.library[f->getQualifiedNameAsString()] |= !plain;
      return out;
    }

    auto Checker::eval_call(const FunctionDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                            const Expr *at) -> Result
    {
      const auto loc = at->getExprLoc();
      const Profile profile = m_unit.profile_of(f);
      const std::string name = f->getQualifiedNameAsString();

      if (isa<CXXDestructorDecl>(f))
      {
        unsupported(at, "calling a destructor by hand");
        return {};
      }
      check_caller(m_unit, f, args, loc);
      if (const auto *m = dyn_cast<CXXMethodDecl>(f); m && m->getParent()->isLambda())
        return call_lambda(m, object, arrow, args, at);
      if (spec_kind(at) != Spec::None)
      {
        m_unit.error(loc, "spec",
                     spec_kind(at) == Spec::Assert
                         ? "AU_ASSERT is a statement of its own"
                         : "specifications go at the top of the function, before any other statement");
        return {};
      }
      if (profile == Profile::System && in_std(f))
        return eval_std(f, object, arrow, args, at);

      Result out;
      out.glvalue = at->isGLValue();
      for (const auto &s : slots_of(at->getType()))
        out.value.slots[s];

      if (f->getBuiltinID() != 0 && listed(Names::HarmlessBuiltin, f->getNameAsString()))
      {
        for (const Expr *a : args)
          rvalue(a);
        return out;
      }

      if (is_maths(f) && profile == Profile::System)
      {
        m_unit.need_arithmetic(at);
        for (const Expr *a : args)
          rvalue(a);
        return out;
      }

      const FunctionDecl *def = nullptr;
      f->isDefined(def);
      const Profile def_profile = def ? m_unit.profile_of(def) : profile;
      if (!relied_on(f))
      {
        const bool foreign = !def && (f->isExternC() || f->getBuiltinID() != 0);
        const Profile p = foreign                                                     ? Profile::System
                          : profile == Profile::Strict || profile == Profile::Trusted ? def_profile
                                                                                      : profile;
        m_unit.error(loc, "unchecked-call",
                     "'" + name + "' is " +
                         (p == Profile::System ? std::string("a system function")
                                               : "in a " + std::string(profile_name(p)) + " file") +
                         ", so Strict cannot rely on it. Call it from a trusted block",
                     foreign ? std::vector<Note>{} : m_unit.why_not_relied_on(p == profile || !def ? f : def));
        return out;
      }
      const auto *method = dyn_cast<CXXMethodDecl>(f);
      if (f->isVariadic())
      {
        unsupported(at, "a call with variable arguments");
        return out;
      }
      if (trusted_reason(f) || profile == Profile::Trusted || def_profile == Profile::Trusted)
        for (size_t i = 0; i < args.size() && i < f->getNumParams(); ++i)
          if (holds_raw(f->getParamDecl(i)->getType()) && !is_null(args[i]))
            m_unit.error(args[i]->getExprLoc(), "raw-pointer",
                         "'" + name +
                             "' is trusted code that could write through this pointer. Call it from a trusted "
                             "block");

      Signature sig = signature_of(pattern_of(f), f);
      if (!sig.problem.empty())
      {
        m_unit.error(loc, "missing-lifetime", "'" + name + "' cannot be called from Strict: " + sig.problem,
                     {m_unit.note(f->getLocation(), "it is declared here")});
        return out;
      }
      if (sig.implied_static && (trusted_reason(f) || profile == Profile::Trusted || def_profile == Profile::Trusted))
      {
        m_unit.error(loc, "missing-lifetime",
                     "'" + name +
                         "' is trusted code that does not say where its result comes from. Write AU_IN(static) "
                         "if it is valid for the whole program",
                     {m_unit.note(f->getLocation(), "it is declared here")});
        return out;
      }
      if (f->getReturnType()->isRValueReferenceType())
      {
        unsupported(at, "a function that returns an rvalue reference");
        return out;
      }

      check_threads(m_unit, f, args, loc);
      check_later(f, args, loc);

      std::vector<QualType> types;
      for (const ParmVarDecl *p : f->parameters())
        types.push_back(p->getType());
      QualType result = isa<CXXConstructorDecl>(f) ? QualType() : f->getReturnType();
      if (const auto *op = dyn_cast<CXXOperatorCallExpr>(at); op && op->getOperator() == OO_Arrow && follows(f))
      {
        // In `x->m`, nobody sees the pointer. So this is a reference to what it points to.
        const auto as_reference = [&](QualType t) {
          return m_ctx.getLValueReferenceType(t->getAs<PointerType>()->getPointeeType());
        };
        result = as_reference(f->getReturnType());
        sig.result = shape_of(as_reference(pattern_of(f)->getReturnType()), result,
                              [](const char *) { return std::string("self"); });
        out = {};
        out.glvalue = true;
        for (const auto &s : slots_of(result))
          out.value.slots[s];
      }
      const size_t before = m_loans.size();
      out = pass(sig, types, result, method, object, arrow, args, at, std::move(out));
      // A number has nothing of another type in it, so the result hardly comes from there.
      if (sig.implied_param && !method && !result->getPointeeType().isNull() && llvm::any_of(types, [&](QualType t) {
            const QualType given = t.getNonReferenceType();
            return t->isReferenceType() && given->isScalarType() &&
                   !m_ctx.hasSameUnqualifiedType(given, result->getPointeeType());
          }))
      {
        Ids ids = out.value.outer;
        add(ids, all_of(out.value.slots));
        for (const int id : ids)
          if (id >= 0 && static_cast<size_t>(id) >= before)
            m_loans[id].through = f;
      }
      out.value.full = !result.isNull() && gives_full(f, 0);
      return out;
    }

    // Hands the arguments to a function that does with them what its signature says. `result` is null for a
    // constructor.
    auto Checker::pass(const Signature &sig, const std::vector<QualType> &types, QualType result,
                       const CXXMethodDecl *method, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                       const Expr *at, Result out) -> Result
    {
      const auto loc = at->getExprLoc();
      const bool has_self = object != nullptr;
      std::vector<const Expr *> all;
      if (has_self)
        all.push_back(object);
      all.insert(all.end(), args.begin(), args.end());
      std::vector<Result> values(all.size());
      if (!all.empty())
        unordered(
            all.size(), at,
            [&](size_t i) {
              Result v = has_self && i == 0 ? eval_object(object, arrow) : eval(all[i]);
              if (!v.glvalue)
                v.value = load(v, all[i]->getExprLoc());
              values[i] = std::move(v);
            },
            order_of(at));

      // The arguments are ready. Now make the borrows, all at once, and see that they can coexist.
      const int outer_call = m_call;
      m_call = m_calls++;
      std::map<std::string, Ids> env;
      std::vector<Value> held;
      // The callee may return what a lambda gave it, or leave it in what it can change. Nobody may have checked its
      // body with this lambda, so do not count on what its lifetimes say.
      Ids given;
      const auto bind = [&](Result &r, const Shape &shape, QualType type, QualType from, bool mut, bool by_ref,
                            SourceLocation where) {
        Value v;
        if (by_ref)
        {
          v.outer = borrow(r, mut, where);
          add(env[shape.outer], v.outer);
          // What it can change counts as a part of it. So a borrow of it may be one of that.
          if (holds_mutable(type))
            add(env[shape.outer], all_of(r.value.slots));
        }
        v.slots = fit(r.value.slots, from, type);
        for (const auto &[s, names] : shape.slots)
          for (const auto &n : names)
            add(env[n], v.slots[s]);
        const Borrowed gives = gives_borrow(type);
        const bool object_gives = !(has_self && held.empty()) && called_gives_borrow(type);
        if (gives.any || object_gives)
        {
          add(given, all_of(v.slots));
          if (gives.tied || object_gives)
            add(given, v.outer);
          if (!by_ref && gives.own && !result.isNull() && !slots_of(result).empty() && !holds_lambda(result))
            m_unit.error(where, "dangling-borrow",
                         "this lambda returns a borrow of its own copy, and is gone when the function returns that. "
                         "Capture by reference");
        }
        held.push_back(std::move(v));
      };

      const size_t shift = has_self ? 1 : 0;
      // An assignment that somebody wrote also makes what was moved from whole again.
      if (has_self && method->getOverloadedOperator() == OO_Equal && copies_own_class(method) && values[0].place &&
          !values[0].part)
        std::erase_if(m_state.moved, [&](const auto &m) { return within_place(m.first, *values[0].place); });
      if (has_self)
        bind(values[0], sig.self, method->getFunctionObjectParameterType(),
             object->getType()->isPointerType() ? object->getType()->getPointeeType() : object->getType(),
             !method->isConst(), true, object->getExprLoc());
      for (size_t i = 0; i < args.size(); ++i)
      {
        const QualType t = types[i];
        if (t->isReferenceType() && t->getPointeeType()->isFunctionType())
          continue; // Checked where it was named, and never gone.
        if (t->isReferenceType() && !values[i + shift].glvalue)
        {
          unsupported(args[i], "this argument");
          continue;
        }
        bind(values[i + shift], sig.params[i], t, args[i]->getType(), mutable_target(t), t->isReferenceType(),
             args[i]->getExprLoc());
      }
      for (const auto &v : held)
        alive(v, loc);
      m_call = outer_call;

      if (const auto it = env.find("static"); it != env.end())
        only_static(it->second, "an argument here", loc);

      // A mutable reference lets the callee replace what the argument holds, with anything of the same lifetime.
      const auto write_back = [&](Result &r, const Shape &shape, QualType type) {
        Slots s;
        for (const auto &[slot, names] : shape.slots)
          for (const auto &n : names)
            add(s[slot], env[n]);
        for (auto &[_, ids] : s)
          add(ids, given);
        if (s.empty())
          return;
        if (!r.place)
          store_through(r.value.outer, s, type, nullptr);
        else if (r.field_slots.empty())
          store(r.place->root, s, type);
        else
          store_field(r.place->root, r.field_slots, s);
      };
      // The callee may call any lambda it was given, with anything else it was given.
      Ids lambdas;
      Ids everything;
      for (const auto &v : held)
      {
        add(lambdas, v.outer);
        add(lambdas, all_of(v.slots));
      }
      for (const auto &[_, ids] : env)
        add(everything, ids);
      flow(lambdas, everything, true);

      if (has_self && !method->isConst())
        write_back(values[0], sig.self, method->getFunctionObjectParameterType());
      for (size_t i = 0; i < args.size(); ++i)
        if (mutable_target(types[i])) // Also after a move: the destructor still runs.
          write_back(values[i + shift], sig.params[i], types[i]);

      if (result.isNull())
      {
        for (auto &[s, ids] : out.value.slots)
          ids = env[s];
        return out;
      }
      if (!sig.result.outer.empty())
        out.value.outer = env[sig.result.outer];
      for (const auto &[s, names] : sig.result.slots)
        for (const auto &n : names)
          add(out.value.slots[s], env[n]);
      if (result->isReferenceType())
        add(out.value.outer, given);
      for (auto &[_, ids] : out.value.slots)
        add(ids, given);
      forget_empty_lambdas(out, result);
      if (is_mutable_span(result))
        mark_mutable(all_of(out.value.slots));
      returns_lambda(result, out);
      return out;
    }

    // A function that is named without being called. Whoever calls it only sees its type, so that has to say as
    // much as the declaration does.
    auto Checker::eval_function(const FunctionDecl *f, const Expr *at) -> Result
    {
      const auto loc = at->getExprLoc();
      const std::string name = "'" + f->getQualifiedNameAsString() + "'";
      Result out;
      out.value.full = true;
      if (!check_caller(m_unit, f, {}, loc))
        return out;
      const auto *type = f->getType()->getAs<FunctionProtoType>();
      const auto *method = dyn_cast<CXXMethodDecl>(f);
      if (!type || type->isVariadic() || (method && !method->isStatic()))
      {
        unsupported(at, "a pointer to this function");
        return out;
      }
      const FunctionDecl *def = nullptr;
      f->isDefined(def);
      if (in_std(f) || m_unit.profile_of(f) == Profile::System || !relied_on(f))
      {
        m_unit.error(loc, "unchecked-call",
                     name + " is not in a Strict or Trusted file, so Strict cannot rely on what calls it through a "
                            "pointer");
        return out;
      }
      const Signature sig = signature_of(pattern_of(f), f);
      if (!sig.problem.empty() || sig.text() != signature_of(type).text())
        m_unit.error(loc, "annotation-mismatch",
                     name + (sig.needs.empty()
                                 ? " has lifetimes that the type of a function pointer cannot say"
                                 : " needs more of what it gets than the type of a function pointer can say"),
                     {m_unit.note(f->getLocation(), "it is declared here")});
      if (trusted_reason(f) || m_unit.profile_of(def ? def : f) == Profile::Trusted)
      {
        if (sig.implied_static)
          m_unit.error(loc, "missing-lifetime",
                       name + " is trusted code that does not say where its result comes from");
        for (const ParmVarDecl *p : f->parameters())
          if (holds_raw(p->getType()))
          {
            m_unit.error(loc, "raw-pointer",
                         name + " is trusted code that could write through a pointer, and calls through a function "
                                "pointer do not show that");
            break;
          }
      }
      return out;
    }

    auto Checker::call_pointer(const CallExpr *e) -> Result
    {
      const auto loc = e->getExprLoc();
      const Expr *callee = e->getCallee()->IgnoreParenImpCasts();
      if (const auto *u = dyn_cast<UnaryOperator>(callee); u && u->getOpcode() == UO_Deref)
      {
        m_visited.insert(u);
        callee = u->getSubExpr()->IgnoreParenImpCasts(); // (*f)() is f().
      }
      Result out;
      out.glvalue = e->isGLValue();
      for (const auto &s : slots_of(e->getType()))
        out.value.slots[s];
      const auto *type = is_function_pointer(callee->getType())
                             ? callee->getType()->getPointeeType()->getAs<FunctionProtoType>()
                             : nullptr;
      if (!type || type->isVariadic() || type->getReturnType()->isRValueReferenceType())
      {
        unsupported(e, "this kind of call");
        return out;
      }
      Result target = eval(callee);
      const bool full = known_full(target);
      load(target, loc);
      if (!full)
      {
        m_unit.error(loc, "maybe-empty",
                     target.place ? "'" + describe(*target.place) + "' may be null. Check it first, as in if (f)"
                                  : std::string("this function pointer may be null. Give it a name, as in const auto f "
                                                "= ..., and check that first"));
        if (target.place)
          m_state.full.insert(*target.place); // Once is enough.
      }
      const Signature sig = signature_of(type);
      if (!sig.problem.empty())
      {
        m_unit.error(loc, "missing-lifetime", "this cannot be called from Strict: " + sig.problem);
        return out;
      }
      std::vector<QualType> types(type->param_type_begin(), type->param_type_end());
      for (const QualType t : types)
        if (!check_type(t, loc))
          return out;
      if (!type->getReturnType()->isVoidType() && !check_type(type->getReturnType(), loc))
        return out;
      return pass(sig, types, type->getReturnType(), nullptr, nullptr, false,
                  ArrayRef<const Expr *>(e->getArgs(), e->getNumArgs()), e, std::move(out));
    }

    // ---- Lambdas ----------------------------------------------------------------------------------

    // The body is checked where the lambda is made. What it does with its captures decides how they are borrowed.
    auto Checker::eval_lambda(const LambdaExpr *e) -> Result
    {
      const auto loc = e->getBeginLoc();
      std::set<const ValueDecl *> written;
      bool self_written = false;
      const auto check = [&](const CXXMethodDecl *op) {
        const LambdaFacts &f = facts(op);
        written.insert(f.written.begin(), f.written.end());
        self_written = self_written || f.self_written;
        m_unit.found.insert(f.found.begin(), f.found.end());
      };
      const FunctionTemplateDecl *generic = e->getLambdaClass()->getDependentLambdaCallOperator();
      if (!generic)
        check(e->getCallOperator());
      else
      {
        // Each use of a generic lambda is its own function. The uses after this point are already known.
        for (const FunctionDecl *f : generic->specializations())
          if (f->getBody())
            check(cast<CXXMethodDecl>(f));
      }
      const bool keeping = keeps(e->getType());
      const auto mark = [&](const Ids &ids) {
        for (const int id : ids)
          if (id >= 0 && m_loans[id].mut)
          {
            m_loans[id].captured = true;
            m_loans[id].keeps = keeping;
          }
      };

      Ids held;
      auto init = e->capture_init_begin();
      for (const LambdaCapture &c : e->captures())
      {
        const Expr *from = *init++;
        if (c.capturesThis() && c.getCaptureKind() == LCK_This)
        {
          Result r = this_object();
          const Ids inside = all_of(r.value.slots);
          const Ids ids = borrow(r, self_written && !m_this->type.isConstQualified(), loc);
          mark(ids);
          add(held, ids);
          add(held, inside);
          continue;
        }
        if (!c.capturesVariable())
        {
          unsupported(e, "a lambda that captures *this or an array of unknown size");
          continue;
        }
        const ValueDecl *v = c.getCapturedVar();
        if (const auto *b = dyn_cast<BindingDecl>(v); b && !m_vars.count(b) && !bound_member(b).second)
        {
          unsupported(e, "a lambda that captures a structured binding of this kind");
          continue;
        }
        if (!check_type(v->getType().getNonReferenceType(), loc))
          continue;
        if (c.getCaptureKind() == LCK_ByCopy)
        {
          add(held, all_of(rvalue(from).slots));
          continue;
        }
        Result r = eval(from);
        const Ids inside = all_of(r.value.slots);
        const Ids ids = borrow(r, written.count(v), loc);
        mark(ids);
        add(held, ids);
        add(held, inside);
      }
      // It may run without a call that shows, as in a destructor. So what it can store, count as stored now.
      flow(held, held, false);
      Result out;
      for (const auto &slot : slots_of(e->getType()))
        out.value.slots[slot] = held;
      return out;
    }

    // Checks the body of a lambda, once.
    auto Checker::facts(const CXXMethodDecl *op) -> const LambdaFacts &
    {
      LambdaFacts &f = m_all_lambdas.facts[op]; // A map never moves what it holds.
      const auto report = [&] {
        m_unit.found.insert(f.found.begin(), f.found.end());
        for (const Diagnostic &d : f.diagnostics)
          m_unit.again(d);
      };
      if (f.done)
      {
        report();
        return f;
      }
      const auto written = m_all_lambdas.written.find(op->getParent()->getCanonicalDecl());
      if (f.running || !op->getBody() || vouched(op, true) || written == m_all_lambdas.written.end())
      {
        // It is being checked right now, or cannot be. It may keep anything, and change anything it captured.
        for (const LambdaCapture &c : op->getParent()->captures())
          if (c.capturesThis())
            f.self_written = c.getCaptureKind() == LCK_This;
          else if (c.capturesVariable() && c.getCaptureKind() == LCK_ByRef &&
                   !c.getCapturedVar()->getType().getNonReferenceType().isConstQualified())
            f.written.insert(c.getCapturedVar());
        for (unsigned i = 0; i < op->getNumParams(); ++i)
        {
          f.keeps_outer.insert(i);
          f.keeps_slots.insert(i);
        }
        // A module may leave out the function that it is written in. Then that is checked with the file that has it,
        // like every function without a body here.
        const auto *in = dyn_cast<FunctionDecl>(op->getParent()->getDeclContext());
        const bool elsewhere = op->isFromASTFile() && in && !in->hasBody();
        if (!f.running && op->getBody() && !elsewhere && relied_on(op) && !vouched(op, true))
          m_unit.error(op->getLocation(), "unsupported", "this lambda cannot be checked where it is written");
        return f;
      }

      f.running = true;
      auto found = std::exchange(m_unit.found, {});
      auto seen = std::exchange(m_unit.results.seen, {});
      auto diagnostics = std::exchange(m_unit.results.diagnostics, {});
      Checker body(m_unit, op, m_all_lambdas);
      body.run_lambda(written->second);
      f.found = std::exchange(m_unit.found, std::move(found));
      f.diagnostics = std::exchange(m_unit.results.diagnostics, std::move(diagnostics));
      m_unit.results.seen = std::move(seen);

      f.written.clear();
      for (const auto &[v, root] : body.m_vars)
        if (body.m_written.count(root))
          f.written.insert(v);
      f.self_written = body.m_this && body.m_written.count(body.m_this);
      f.keeps_outer.clear();
      f.keeps_slots.clear();
      f.returns_own = body.m_returns_own;
      f.result_is_tied = f.returns_own || !op->isConst() || !f.written.empty() || f.self_written ||
                         llvm::any_of(op->getParent()->captures(), [](const LambdaCapture &c) {
                           if (!c.capturesVariable())
                             return c.getCaptureKind() == LCK_StarThis;
                           const QualType t = c.getCapturedVar()->getType();
                           return holds_mutable(t) || holds_lambda(t);
                         });
      f.keeps_own = body.m_escaped.count(body.region("<closure>")) != 0;
      for (unsigned i = 0; i < body.m_sig.params.size(); ++i)
      {
        const Shape &p = body.m_sig.params[i];
        const auto kept = [&](const std::string &n) {
          const auto region = body.m_regions.find(n);
          return region != body.m_regions.end() && body.m_escaped.count(region->second);
        };
        if (kept(p.outer))
          f.keeps_outer.insert(i);
        for (const auto &[_, names] : p.slots)
          if (llvm::any_of(names, kept))
            f.keeps_slots.insert(i);
      }
      f.running = false;
      f.done = true;
      report();
      return f;
    }

    // True when a lambda inside a type may leave what it is called with in what it captured.
    auto Checker::keeps(QualType t) -> bool
    {
      const auto all = lambdas_in(t);
      bool may = false;
      const auto look = [&](const CXXMethodDecl *op) {
        const LambdaFacts &f = facts(op);
        may |= !f.keeps_outer.empty() || !f.keeps_slots.empty();
      };
      for (const CXXRecordDecl *r : all)
        if (const FunctionTemplateDecl *generic = r->getDependentLambdaCallOperator())
        {
          for (const FunctionDecl *f : generic->specializations())
            if (f->getBody())
              look(cast<CXXMethodDecl>(f));
        }
        else
          look(r->getLambdaCallOperator());
      return may;
    }

    // How calling a lambda inside a type may give a borrow, or something that holds one.
    auto Checker::gives_borrow(QualType t) -> Borrowed
    {
      Borrowed all;
      const auto look = [&](const FunctionDecl *f) {
        const QualType result = f->getReturnType();
        if (!result->isReferenceType() && slots_of(result).empty())
          return;
        const LambdaFacts &known = facts(cast<CXXMethodDecl>(f));
        all.any = true;
        all.tied |= known.result_is_tied;
        all.own |= known.returns_own;
      };
      for (const CXXRecordDecl *r : lambdas_in(t))
        if (const FunctionTemplateDecl *generic = r->getDependentLambdaCallOperator())
        {
          for (const FunctionDecl *f : generic->specializations())
            if (f->getBody())
              look(f);
        }
        else
          look(r->getLambdaCallOperator());
      return all;
    }

    // The same for an object of a class with an operator() that somebody wrote.
    auto Checker::called_gives_borrow(QualType t) -> bool
    {
      const CXXRecordDecl *r = record_of(t.getNonReferenceType());
      if (!r || r->isLambda() || in_std(r) || !r->hasDefinition())
        return false;
      return llvm::any_of(r->lookup(m_ctx.DeclarationNames.getCXXOperatorName(OO_Call)), [&](const NamedDecl *d) {
        const FunctionDecl *f = d->getAsFunction();
        const QualType result = f ? f->getReturnType() : QualType();
        if (!f || record_of(result.getNonReferenceType()) == r)
          return true;
        // Without members, there is nothing in it that it could give.
        return !r->isEmpty() &&
               (isa<FunctionTemplateDecl>(d) || result->isReferenceType() || !slots_of(result).empty());
      });
    }

    // What a parameter marked AU_CALLED_LATER gets. Whoever calls it only sees the types of its parameters and result.
    // So those have to say everything, as with a function pointer.
    auto Checker::check_later(const FunctionDecl *f, ArrayRef<const Expr *> args, SourceLocation loc) -> void
    {
      for (unsigned i = 0; i < f->getNumParams(); ++i)
      {
        if (!is_called_later(f, i))
          continue;
        QualType t = f->getParamDecl(i)->getType().getNonReferenceType();
        if (t->isFunctionType())
          t = m_ctx.getPointerType(t);
        const auto refuse = [&](const std::string &why) {
          m_unit.error(i < args.size() ? args[i]->getExprLoc() : loc, "annotation-mismatch",
                       "this is called later, by code that does not see it, and " + why,
                       {m_unit.note(f->getLocation(), "it is declared here")});
        };
        const CXXRecordDecl *r = record_of(t);
        const FunctionProtoType *type =
            is_function_pointer(t) ? t->getPointeeType()->getAs<FunctionProtoType>() : nullptr;
        const CXXMethodDecl *op = nullptr;
        if (r && r->isLambda() && !r->isGenericLambda())
        {
          op = r->getLambdaCallOperator();
          type = op->getType()->getAs<FunctionProtoType>();
        }
        if (!type || type->isVariadic())
        {
          refuse("only a function, or a lambda whose parameters have types, can be checked for that");
          continue;
        }
        const Signature plain = signature_of(type);
        if (!type->getReturnType()->isVoidType() && (!plain.result.outer.empty() || !plain.result.slots.empty()))
        {
          refuse("its result is a borrow, or holds one. Return a value that owns what it needs");
          continue;
        }
        if (!op)
          continue;
        const Signature own = signature_of(pattern_of(op), op);
        Signature shown = plain;
        shown.result = own.result;
        if (own.text() != shown.text())
          refuse("it needs more of what it gets than the types of its parameters say");
        else if (keeps(t))
          refuse("it may keep a borrow of what it gets. Keep a copy instead");
      }
    }

    // A lambda that nobody evaluates here, such as a global or one made from its type. Its body still counts.
    auto Checker::use_lambda_type(QualType t) -> void
    {
      if (holds_lambda(t))
        static_cast<void>(keeps(t));
    }

    auto Checker::note_lambdas(QualType t, const Ids &ids) -> void
    {
      if (!holds_lambda(t) && !holds_mutable(t))
        return;
      add(holds_lambda(t) ? m_lambda_regions : m_mutable_regions, ids);
      if (keeps(t))
        add(m_keeping_regions, ids);
    }

    // The body of a lambda. The caller does not see which capture went where, so it assumes that anything may
    // have. That leaves little to check at the end: nothing local gets out, and nor does the lambda's own storage.
    auto Checker::run_lambda(const LambdaExpr *e) -> void
    {
      m_lambda = e;
      m_kept = new_root("what a lambda keeps", m_ctx.VoidPtrTy, false, e->getBeginLoc());
      m_sig = signature_of(pattern_of(m_f), m_f);
      if (m_f->isVariadic() || !m_f->getReturnType()->isVoidType())
        if (m_f->isVariadic() || !check_type(m_f->getReturnType(), e->getBeginLoc()))
          return;
      if (is_mutable_span(m_f->getReturnType()))
      {
        m_unit.error(e->getBeginLoc(), "unsupported", "a lambda cannot return a span that can change something yet");
        return;
      }
      open_scope();
      const Ids captures = {region("<captures>")};
      auto from = e->capture_init_begin();
      for (const LambdaCapture &c : e->captures())
      {
        const Expr *init = *from++;
        if (!c.capturesThis() || !init || !init->getType()->isPointerType())
          continue;
        const QualType self = init->getType()->getPointeeType();
        m_this = new_root("*this", self, true, e->getBeginLoc());
        m_state.values[m_this].outer = captures;
        for (const auto &slot : slots_of(self))
          m_state.values[m_this].slots[slot] = captures;
        note_lambdas(self, captures);
      }
      for (const LambdaCapture &c : e->captures())
      {
        const ValueDecl *v = c.capturesVariable() ? c.getCapturedVar() : nullptr;
        if (!v)
          continue;
        const bool copy = c.getCaptureKind() == LCK_ByCopy;
        QualType type = v->getType().getNonReferenceType();
        if (copy && !e->isMutable())
          type.addConst();
        auto root = std::make_unique<Root>(Root{v->getNameAsString(), type, true, false, v->getLocation()});
        Value &value = m_state.values[root.get()];
        value.outer = copy ? Ids{region("<closure>")} : captures;
        for (const auto &slot : slots_of(type))
          value.slots[slot] = captures;
        note_lambdas(type, captures);
        m_vars[v] = root.get();
        m_captures.push_back(root.get());
        m_roots.push_back(std::move(root));
      }
      if (!declare_params())
        return;
      const auto *body = cast<CompoundStmt>(m_f->getBody());
      find_blocks(body, m_blocks, m_bad_blocks);
      visit_compound(body, false);
      if (m_state.reachable)
        leave(nullptr, body->getRBracLoc());
      check_skipped();
    }

    // Looks for anything that runs inside an expression that was checked, but was not checked itself. There should
    // be nothing. If there is, the checker has a bug, and refusing the code is the safe answer.
    auto Checker::check_skipped() -> void
    {
      if (!m_unit.found.empty())
        return; // An error can end the checking of an expression early.
      const std::function<void(const Stmt *)> look = [&](const Stmt *s) {
        const auto *e = dyn_cast_or_null<Expr>(s);
        if (!e || m_visited.count(e) ||
            isa<UnaryExprOrTypeTraitExpr, CXXNoexceptExpr, CXXTypeidExpr, LambdaExpr, CXXDefaultInitExpr,
                CXXDefaultArgExpr>(e))
          return;
        const auto *b = dyn_cast<BinaryOperator>(e);
        const auto *u = dyn_cast<UnaryOperator>(e);
        if (isa<CallExpr, StmtExpr, CXXNewExpr, CXXDeleteExpr, CXXThrowExpr, CXXConstCastExpr, CXXReinterpretCastExpr,
                CStyleCastExpr>(e) ||
            (b && b->isAssignmentOp()) || (u && (u->isIncrementDecrementOp() || u->getOpcode() == UO_Deref)))
          return unsupported(e, "this part of an expression");
        for (const Stmt *c : e->children())
          look(c);
      };
      for (const Stmt *e : m_visited)
        for (const Stmt *c : e->children())
          look(c);
    }

    // The initial value of a global, or of a field where it is declared. No local variable is around.
    auto Checker::run_constant(const Expr *init, QualType t, bool is_field) -> void
    {
      auto found = std::exchange(m_unit.found, {});
      m_kept = new_root("what a lambda keeps", m_ctx.VoidPtrTy, false, init->getBeginLoc());
      open_scope();
      Ids held;
      if (t->isReferenceType())
      {
        Result r = eval(init);
        held = borrow(r, mutable_target(t), init->getExprLoc());
        add(held, all_of(r.value.slots));
      }
      else
        held = all_of(fit(rvalue(init).slots, init->getType(), t));
      end_temporaries(0, init->getEndLoc());
      // C++ itself makes sure of this for a global with a constant value.
      if (is_field)
        only_static(held, "this field", init->getExprLoc());
      check_skipped();
      m_unit.found.insert(found.begin(), found.end());
    }

    auto Checker::call_lambda(const CXXMethodDecl *f, const Expr *object, bool arrow, ArrayRef<const Expr *> args,
                              const Expr *at) -> Result
    {
      const auto loc = at->getExprLoc();
      Result out;
      out.glvalue = at->isGLValue();
      for (const auto &s : slots_of(at->getType()))
        out.value.slots[s];
      if (f->getOverloadedOperator() != OO_Call || !object || f->isVariadic())
      {
        unsupported(at, "this use of a lambda");
        return out;
      }
      if (!relied_on(f))
      {
        m_unit.error(loc, "unchecked-call", "this lambda is not written in a Strict or Trusted file");
        return out;
      }
      check_threads(m_unit, f, args, loc);
      check_later(f, args, loc);
      std::vector<const Expr *> all = {object};
      all.insert(all.end(), args.begin(), args.end());
      std::vector<Result> values(all.size());
      unordered(
          all.size(), at,
          [&](size_t i) {
            Result v = i == 0 ? eval_object(object, arrow) : eval(all[i]);
            if (!v.glvalue)
              v.value = load(v, all[i]->getExprLoc());
            values[i] = std::move(v);
          },
          order_of(at));

      const int outer_call = m_call;
      m_call = m_calls++;
      std::vector<Value> held;
      const LambdaFacts known = facts(f);
      Ids stored;  // What the body could leave in anything it can change.
      Ids inside;  // What the lambda holds.
      Ids targets; // What it was given to change.
      Ids passed;
      Ids given; // What the result could borrow.
      Ids shown; // What a lambda that the body calls could get.
      for (size_t i = 0; i < values.size(); ++i)
      {
        const QualType t = i == 0 ? QualType() : f->getParamDecl(i - 1)->getType();
        Value v;
        v.slots = values[i].value.slots;
        if (i == 0 || t->isReferenceType())
          v.outer = borrow(values[i], i == 0 ? !f->isConst() : mutable_target(t), all[i]->getExprLoc());
        if (i == 0)
          add(inside, all_of(v.slots));
        if (i != 0 && known.keeps_outer.count(static_cast<unsigned>(i - 1)))
          add(stored, v.outer);
        if (i == 0 || known.keeps_slots.count(static_cast<unsigned>(i - 1)))
          add(stored, all_of(v.slots));
        if (i != 0 && mutable_target(t))
          add(targets, v.outer);
        add(passed, all_of(v.slots));
        if (i != 0 || known.result_is_tied)
          add(given, v.outer);
        if (i != 0 || known.keeps_own)
          add(shown, v.outer);
        held.push_back(std::move(v));
      }
      for (const auto &v : held)
        alive(v, loc);
      m_call = outer_call;

      add(given, passed);
      add(shown, passed);
      const Slots everything = {{"", stored}};
      flow(inside, stored, false);
      flow(passed, shown, true);
      store_through(targets, everything, m_ctx.VoidPtrTy, nullptr);
      if (!f->isConst())
      {
        if (values[0].place)
          store(values[0].place->root, everything, m_ctx.VoidPtrTy);
        else
          store_through(values[0].value.outer, everything, m_ctx.VoidPtrTy, nullptr);
      }
      if (out.glvalue)
        out.value.outer = given;
      for (auto &[_, ids] : out.value.slots)
        ids = given;
      returns_lambda(f->getReturnType(), out);
      return out;
    }

    // ---- Statements -------------------------------------------------------------------------------

    auto Checker::declare(const VarDecl *v) -> void
    {
      if (v->hasAttrs())
        if (const auto reason = reason_in(v->getAttrs(), m_ctx.getSourceManager()))
          return declare_trusted(v, *reason);
      const QualType t = v->getType();
      const auto loc = v->getLocation();
      if (v->isStaticLocal() || v->getTLSKind() != VarDecl::TLS_None)
      {
        if (!t.isConstQualified())
          m_unit.error(loc, "mutable-global", "a static local that can change is a global in disguise");
        return;
      }
      const auto *parts = dyn_cast<DecompositionDecl>(v);
      if (parts)
        for (const BindingDecl *b : parts->bindings())
          if (!bound_member(b).second)
          {
            m_unit.error(loc, "unsupported",
                         "structured bindings are only supported for a std::pair, and for a class with public members "
                         "of its own");
            return;
          }
      if (t->isRValueReferenceType())
      {
        m_unit.error(loc, "unsupported", "a local rvalue reference is not supported. Use a value");
        return;
      }
      const bool position = !t->isReferenceType() && is_position(t);
      const bool type_ok = position || check_type(t, loc);
      Root *root = new_root(v->getNameAsString(), t, t->isReferenceType(), loc);
      if (parts)
      {
        for (const BindingDecl *b : parts->bindings())
        {
          root->name += (root->name.empty() ? "[" : ", ") + b->getNameAsString();
          root->parts[bound_member(b).second] = b->getNameAsString();
        }
        root->name += "]";
      }
      const auto known = [&] { m_vars[v] = root; };
      m_vars.erase(v); // From an earlier round of a loop.
      m_scopes.back().push_back(root);
      const Expr *init = v->getInit();
      if (!type_ok || !init)
        known();
      if (!type_ok)
        return;
      if (!init)
      {
        m_unit.error(loc, "uninitialized", "'" + v->getNameAsString() + "' has no initial value");
        return;
      }

      const auto from = m_temporaries.size();
      const VarDecl *outer = std::exchange(m_declaring, v);
      Value held;
      bool full = false;
      if (position)
      {
        const auto errors = m_unit.results.diagnostics.size();
        Value v = eval_position(init, false);
        full = v.full;
        if (!container_of(v) && m_state.reachable && m_unit.results.diagnostics.size() == errors)
          refuse_iterator(init, "it is not clear which container this iterator belongs to");
        held.slots = keep_position(std::move(v), loc).slots;
      }
      else if (root->is_ref)
      {
        Result r = eval(init);
        full = known_full(r);
        held.outer = borrow(r, mutable_target(t), init->getExprLoc());
        held.slots = fit(r.value.slots, init->getType(), t);
      }
      else
      {
        const Value v = rvalue(init);
        full = v.full;
        held.slots = fit(v.slots, init->getType(), t);
      }
      m_declaring = outer;
      known();
      m_state.values[root] = std::move(held);
      if (full)
        m_state.full.insert(Place{root, root->is_ref, {}});
      end_temporaries(from, init->getEndLoc());
    }

    auto Checker::within(const Ids &ids, const Ids &allowed, const std::string &what, SourceLocation loc) -> void
    {
      for (const int id : ids)
      {
        if (id >= 0 || allowed.count(id))
          continue;
        m_unit.error(loc, "lifetime-mismatch",
                     what + " borrows from " + region_text(id) + ", which its lifetime does not allow");
        return;
      }
    }

    // `({ ... })`, a GNU extension: a block whose last expression is its value. AU_TRY uses it.
    auto Checker::eval_block(const StmtExpr *e) -> Result
    {
      if (m_bad_blocks.count(e))
      {
        m_unit.error(e->getBeginLoc(), "unsupported",
                     "this can return in the middle of an expression that has made something else that must be "
                     "destroyed. Move one of them into a variable of its own first");
        return {};
      }
      if (!m_blocks.count(e))
      {
        unsupported(e, "a statement expression here");
        return {};
      }
      const std::function<const Stmt *(const Stmt *)> strange = [&](const Stmt *s) -> const Stmt * {
        if (!s || isa<Expr, DeclStmt, NullStmt, ReturnStmt>(s))
          return nullptr;
        if (!isa<CompoundStmt, IfStmt, AttributedStmt>(s))
          return s;
        for (const Stmt *c : s->children())
          if (const Stmt *found = strange(c))
            return found;
        return nullptr;
      };
      const CompoundStmt *body = e->getSubStmt();
      if (const Stmt *s = strange(body))
      {
        unsupported(s, "this statement inside a statement expression");
        return {};
      }

      const Expr *last = nullptr;
      if (!e->getType()->isVoidType() && !body->body_empty())
        last = dyn_cast<Expr>(body->body_back());
      if (!last && !e->getType()->isVoidType())
      {
        unsupported(e, "a statement expression without a value at its end");
        return {};
      }
      ++m_in_block;
      open_scope();
      for (const Stmt *c : body->body())
        if (c != last)
          visit(c);
      Value value;
      if (last && m_state.reachable)
        value = full(last);
      close_scope(body->getRBracLoc());
      --m_in_block;
      if (!m_state.reachable)
        return {};
      alive(value, e->getEndLoc()); // It must not borrow from what the block declared.
      Result r;
      r.value = std::move(value);
      return r;
    }

    // Leaves the function: every local dies, and what goes out must not depend on them.
    auto Checker::leave(const Expr *value, SourceLocation loc) -> void
    {
      if (value && returns_terminated(m_f) && !is_terminated(value))
        m_unit.error(value->getExprLoc(), "raw-pointer",
                     "this may be null or not null-terminated, and the function says AU_NULL_TERMINATED");
      Value result;
      const QualType t = m_f->getReturnType();
      if (m_f->isNoReturn())
        m_unit.error(loc, "missing-return", "this function says that it never returns, and here it does");
      if (!value && !t->isVoidType() && !m_f->isMain() && !isa<CXXConstructorDecl, CXXDestructorDecl>(m_f))
        m_unit.error(loc, "missing-return", "this can end without returning a value");
      const auto from = m_temporaries.size();
      if (value && !t->isVoidType())
      {
        Result r = eval(value);
        if (t->isReferenceType())
        {
          result.outer = borrow(r, mutable_target(t), loc);
          result.slots = fit(r.value.slots, value->getType(), t);
        }
        else
          result.slots = fit(load(r, loc).slots, value->getType(), t);
      }
      else if (value)
        rvalue(value);
      end_temporaries(from, loc);
      if (m_in_block != 0)
      {
        // So do the temporaries of the expression around the block, but only on this path.
        const std::vector<const Root *> all = m_temporaries;
        end_temporaries(0, loc);
        m_temporaries = all;
      }
      for (auto scope = m_scopes.rbegin(); scope != m_scopes.rend(); ++scope)
        for (auto root = scope->rbegin(); root != scope->rend(); ++root)
          die(*root, loc);
      if (const auto *method = dyn_cast<CXXMethodDecl>(m_f);
          m_this && !m_lambda && !isa<CXXDestructorDecl>(m_f) && method->getRefQualifier() != RQ_RValue)
        whole_again(m_this, loc);
      if (m_unsettled && !m_lambda && !isa<CXXDestructorDecl>(m_f) && !settled())
        unsettled(loc);

      alive(result, loc);
      const Ids kept_by_lambdas = all_of(m_state.values[m_kept].slots);
      alive(kept_by_lambdas, loc);
      if (m_lambda)
      {
        m_returns_own |= result.outer.count(region("<closure>")) || all_of(result.slots).count(region("<closure>"));
        add(m_escaped, kept_by_lambdas);
        // Only a result may borrow from the lambda itself, because the caller accounts for that.
        const auto kept = [&](const Root *root) {
          const Ids now = all_of(m_state.values[root].slots);
          alive(now, loc);
          add(m_escaped, now);
          if (now.count(region("<closure>")))
            m_unit.error(loc, "lifetime-mismatch",
                         "'" + root->name + "' now borrows from the lambda's own copy of a variable");
        };
        for (const Root *root : m_captures)
          kept(root);
        if (m_this)
          kept(m_this);
        // A parameter starts out with its own borrows, so only what is new there was kept.
        for (unsigned i = 0; i < m_f->getNumParams(); ++i)
          if (const ParmVarDecl *p = m_f->getParamDecl(i); mutable_target(p->getType()) && m_vars.count(p))
          {
            Ids own;
            for (const auto &[_, names] : m_sig.params[i].slots)
              add(own, region_ids(names));
            const Ids before = m_escaped;
            kept(m_vars[p]);
            for (const int id : own)
              if (!before.count(id))
                m_escaped.erase(id);
          }
        m_state.reachable = false;
        return;
      }
      within(result.outer, allowed_ids({m_sig.result.outer}), "the result", loc);
      for (const auto &[s, ids] : result.slots)
        if (const auto it = m_sig.result.slots.find(s); it != m_sig.result.slots.end())
          within(ids, allowed_ids(it->second), "the result", loc);

      // The caller can see through these, so what they hold now must still fit the signature.
      const auto still_fits = [&](const Root *root, const Shape &shape) {
        const Slots &now = m_state.values[root].slots;
        for (const auto &[s, names] : shape.slots)
          if (const auto it = now.find(s); it != now.end())
          {
            alive(it->second, loc);
            within(it->second, region_ids(names), "'" + root->name + "' now", loc);
          }
      };
      if (m_this)
        still_fits(m_this, m_sig.self);
      for (unsigned i = 0; i < m_f->getNumParams(); ++i)
        if (mutable_target(m_f->getParamDecl(i)->getType()) && m_vars.count(m_f->getParamDecl(i)))
          still_fits(m_vars[m_f->getParamDecl(i)], m_sig.params[i]);
      m_state.reachable = false;
    }

    // True when `s` can jump to somewhere outside itself, other than by returning.
    auto jumps_out(const Stmt *s, bool in_loop = false, bool in_switch = false) -> bool
    {
      if (!s || isa<LambdaExpr>(s))
        return false;
      if (isa<GotoStmt, IndirectGotoStmt>(s) || (isa<BreakStmt>(s) && !in_loop && !in_switch) ||
          (isa<ContinueStmt>(s) && !in_loop))
        return true;
      in_loop = in_loop || isa<ForStmt, WhileStmt, DoStmt, CXXForRangeStmt>(s);
      in_switch = in_switch || isa<SwitchStmt>(s);
      for (const Stmt *c : s->children())
        if (jumps_out(c, in_loop, in_switch))
          return true;
      return false;
    }

    struct Mentions : RecursiveASTVisitor<Mentions>
    {
      // A variable, or the part of it that is named. `var` is null for `this`.
      struct Name
      {
        const VarDecl *var;
        std::vector<const FieldDecl *> path;
        bool number;                          // Only its value is used, and that is a number.
        const BindingDecl *binding = nullptr; // Then `var` is the hidden variable, and `path` starts at that.
      };

      std::vector<Name> names;
      bool returns = false;

      auto shouldVisitImplicitCode() const -> bool
      {
        return true;
      }

      auto VisitImplicitCastExpr(ImplicitCastExpr *e) -> bool
      {
        if (e->getCastKind() == CK_LValueToRValue && !m_in_lambda &&
            (e->getType()->isArithmeticType() || e->getType()->isEnumeralType()))
          m_read.insert(e->getSubExpr()->IgnoreParens());
        return true;
      }

      // Calls come from the outside in, so the longest name is seen first.
      auto VisitMemberExpr(MemberExpr *e) -> bool
      {
        if (m_seen.count(e))
          return true;
        std::vector<const FieldDecl *> path;
        const Expr *at = e;
        while (const auto *m = dyn_cast<MemberExpr>(at))
        {
          const auto *f = dyn_cast<FieldDecl>(m->getMemberDecl());
          const Expr *base = m->getBase()->IgnoreParens();
          if (!f || (m->isArrow() && !isa<CXXThisExpr>(base->IgnoreImpCasts())))
            return true;
          path.insert(path.begin(), f);
          // Members of a union share their place, and a reference leads somewhere else.
          if (f->getParent()->isUnion() || f->getType()->isReferenceType())
            path.clear();
          m_seen.insert(at);
          at = m->isArrow() ? base->IgnoreImpCasts() : base;
        }
        const auto *d = dyn_cast<DeclRefExpr>(at);
        const auto *b = d ? dyn_cast<BindingDecl>(d->getDecl()) : nullptr;
        const auto [bound, member] = b ? bound_member(b) : std::pair<const VarDecl *, const FieldDecl *>();
        const auto *v = b ? bound : d ? dyn_cast<VarDecl>(d->getDecl()) : nullptr;
        if (!v && !isa<CXXThisExpr>(at))
          return true;
        m_seen.insert(at);
        if (b)
        {
          path.insert(path.begin(), member);
          if (!member || member->getType()->isReferenceType())
            path.clear();
        }
        names.push_back({v, path, m_read.count(e) != 0 && !path.empty(), b});
        return true;
      }

      auto VisitDeclRefExpr(DeclRefExpr *e) -> bool
      {
        if (const auto *v = dyn_cast<VarDecl>(e->getDecl()); v && !m_seen.count(e))
          names.push_back({v, {}, m_read.count(e) != 0});
        if (const auto *b = dyn_cast<BindingDecl>(e->getDecl()); b && !m_seen.count(e))
          if (const auto [v, member] = bound_member(b); v)
          {
            const bool plain = member && !member->getType()->isReferenceType();
            names.push_back(
                {v, plain ? std::vector{member} : std::vector<const FieldDecl *>(), plain && m_read.count(e) != 0, b});
          }
        return true;
      }

      auto VisitCXXThisExpr(CXXThisExpr *e) -> bool
      {
        if (!m_seen.count(e))
          names.push_back({nullptr, {}, false});
        return true;
      }

      auto VisitReturnStmt(ReturnStmt *) -> bool
      {
        returns = true;
        return true;
      }

      auto TraverseLambdaBody(LambdaExpr *e, DataRecursionQueue * = nullptr) -> bool
      {
        const bool before = returns;                             // A lambda's return is not this function's.
        const bool in_lambda = std::exchange(m_in_lambda, true); // It may hold a borrow of what it reads.
        const bool ok = TraverseStmt(e->getBody());
        returns = before;
        m_in_lambda = in_lambda;
        return ok;
      }

  private:
      std::set<const Expr *> m_read;
      std::set<const Expr *> m_seen;
      bool m_in_lambda = false;
    };

    auto mentions_in(const Stmt *s) -> Mentions
    {
      Mentions m;
      m.TraverseStmt(const_cast<Stmt *>(s));
      return m;
    }

    auto Checker::places_in(const Mentions &mentions) -> std::vector<std::pair<Place, bool>>
    {
      std::vector<std::pair<Place, bool>> places;
      for (const auto &n : mentions.names)
      {
        const Root *root = nullptr;
        if (const auto it = n.binding ? m_vars.find(n.binding) : m_vars.end(); it != m_vars.end())
        {
          // Captured by this lambda, where it is a variable of its own.
          std::vector<const FieldDecl *> path = n.path;
          if (!path.empty())
            path.erase(path.begin());
          places.emplace_back(Place{it->second, it->second->is_ref, path}, n.number);
          continue;
        }
        if (!n.var)
          root = m_this;
        else if (const auto it = m_vars.find(n.var); it != m_vars.end())
          root = it->second;
        if (root)
          places.emplace_back(Place{root, root->is_ref, n.path}, n.number);
      }
      return places;
    }

    auto Checker::touch(const Mentions &mentions, SourceLocation loc) -> void
    {
      const auto places = places_in(mentions);
      for (const auto &[place, _] : places)
        alive(Value{{}, contents(place.root)}, loc);
      for (const auto &[place, number] : places)
      {
        const bool constant = number || place.root->type.isConstQualified();
        access(place, !constant, constant ? EndedBy::Read : EndedBy::Write, loc);
      }
    }

    // A variable whose initial value is not checked. It may borrow from everything the initializer mentions.
    auto Checker::declare_trusted(const VarDecl *v, const std::string &reason) -> void
    {
      const auto loc = v->getLocation();
      if (reason.empty())
        m_unit.error(loc, "trusted-reason",
                     "trusted code must say why: AU_TRUSTED(\"reason\"), or a SAFETY: comment right above AU_UNSAFE");
      m_unit.results.trusted.push_back({m_unit.position(loc),
                                        "variable '" + v->getNameAsString() + "' in " + m_f->getQualifiedNameAsString(),
                                        reason});
      const QualType t = v->getType();
      if (!check_type(t, loc))
        return;
      const Root *root = new_root(v->getNameAsString(), t, t->isReferenceType(), loc);
      Value held;
      if (v->getInit())
      {
        const Mentions mentions = mentions_in(v->getInit());
        touch(mentions, loc);
        const auto slots = slots_of(t);
        Ids ids;
        if (root->is_ref || !slots.empty())
          for (const auto &[from, number] : places_in(mentions))
          {
            add(ids, all_of(contents(from.root)));
            if (number) // Nothing can point to a copy of it.
              continue;
            add(ids, m_state.values[from.root].outer);
            ids.insert(lend(from, mutable_target(t) || holds_raw(t) || is_mutable_span(t), loc));
          }
        if (is_mutable_span(t))
          mark_mutable(ids);
        if (root->is_ref)
          held.outer = ids;
        for (const auto &slot : slots)
          held.slots[slot] = ids;
      }
      m_vars[v] = root;
      m_scopes.back().push_back(root);
      m_state.values[root] = std::move(held);
    }

    auto Checker::visit_trusted(const Stmt *s, SourceLocation loc, const std::string &reason) -> void
    {
      // What a return in here gives back is not checked, so nothing would hold it to what was assumed.
      if (m_sig.implied_static && !holds_raw(m_f->getReturnType()) && returns_inside(s))
        m_unit.error(loc, "missing-lifetime",
                     "'" + m_f->getNameAsString() +
                         "' returns a borrow from a trusted block, and does not say where it comes from. Write "
                         "AU_IN(static) if it is valid for the whole program");
      if (jumps_out(s))
        m_unit.error(loc, "unsupported", "a trusted block may not use break, continue or goto to leave itself");
      if (reason.empty())
        m_unit.error(loc, "trusted-reason",
                     "trusted code must say why: AU_TRUSTED(\"reason\"), or a SAFETY: comment right above AU_UNSAFE");
      m_unit.results.trusted.push_back({m_unit.position(loc), "block in " + m_f->getQualifiedNameAsString(), reason});

      // Nothing inside is checked, so assume every variable it mentions is changed unless it is const.
      const Mentions mentions = mentions_in(s);
      touch(mentions, s->getBeginLoc());
      // A block that always returns ends the path. One that may return is trusted to return something valid.
      if (mentions.returns)
        if (const auto *body = dyn_cast<CompoundStmt>(s);
            isa<ReturnStmt>(s) || (body && !body->body_empty() && isa<ReturnStmt>(body->body_back())))
          m_state.reachable = false;
    }

    auto Checker::visit_spec(const Stmt *s) -> void
    {
      const VarDecl *result = nullptr;
      if (spec_kind(s) == Spec::Proven || spec_kind(s) == Spec::Example) // An example is no part of the function.
        return;
      const Expr *condition = spec_condition(m_unit, m_f, s, result);
      if (!condition)
      {
        m_unit.error(s->getBeginLoc(), "spec", "this specification could not be read");
        return;
      }
      // Checked like any expression, then forgotten: a specification never runs in a normal build.
      const State before = m_state;
      const auto log = m_log.size();
      open_scope();
      if (result)
      {
        const Root *root = new_root(result->getNameAsString(), result->getType(), false, result->getLocation());
        for (const auto &slot : slots_of(root->type))
          m_state.values[root].slots[slot];
        m_vars[result] = root;
      }
      full(condition);
      m_scopes.pop_back();
      for (size_t i = log; i < m_log.size(); ++i)
        if (m_log[i].write)
        {
          m_unit.error(m_log[i].loc, "spec", "a specification must not change anything");
          break;
        }
      m_log.resize(log);
      m_state = before;
    }

    auto Checker::visit_compound(const CompoundStmt *s, bool specs) -> void
    {
      open_scope();
      for (const Stmt *c : s->body())
      {
        if (specs && spec_kind(c) != Spec::None)
        {
          visit_spec(c);
          continue;
        }
        specs = false;
        visit(c);
      }
      close_scope(s->getRBracLoc());
    }

    // If `e` only asks whether a variable, or a member of one, owns something: which one, and the answer that means
    // yes.
    auto Checker::null_test(const Expr *e) -> std::optional<std::pair<Place, bool>>
    {
      const auto named = [&](const Expr *x) -> std::optional<Place> {
        x = x->IgnoreParenImpCasts();
        if (!may_be_empty(x->getType()))
          return {};
        // Only names: evaluating one a second time changes nothing.
        for (const Expr *part = x;;)
          if (const auto *m = dyn_cast<MemberExpr>(part); m && isa<FieldDecl>(m->getMemberDecl()))
            part = m->getBase()->IgnoreParenImpCasts();
          else if (isa<CXXThisExpr>(part) || isa<DeclRefExpr>(part))
            break;
          else
            return {};
        return eval(x).place;
      };
      const auto answer = [&](const Expr *x, bool yes) -> std::optional<std::pair<Place, bool>> {
        if (const auto p = named(x))
          return std::pair{*p, yes};
        return {};
      };

      e = e->IgnoreParenImpCasts();
      if (m_end_test && m_end_test->first == e)
        return std::exchange(m_end_test, std::nullopt)->second;
      const Expr *a = nullptr;
      const Expr *b = nullptr;
      bool equal = false;
      if (const auto *o = dyn_cast<CXXOperatorCallExpr>(e);
          o && o->getNumArgs() == 2 && o->getDirectCallee() && in_std(o->getDirectCallee()) &&
          (o->getOperator() == OO_EqualEqual || o->getOperator() == OO_ExclaimEqual))
      {
        a = o->getArg(0);
        b = o->getArg(1);
        equal = o->getOperator() == OO_EqualEqual;
      }
      else if (const auto *c = dyn_cast<BinaryOperator>(e); c && c->isEqualityOp())
      {
        a = c->getLHS();
        b = c->getRHS();
        equal = c->getOpcode() == BO_EQ;
      }
      else if (is_function_pointer(e->getType()))
        return answer(e, true);
      else
      {
        const auto *c = dyn_cast<CXXMemberCallExpr>(e);
        const bool asks = c && c->getMethodDecl() && isa<CXXConversionDecl>(c->getMethodDecl());
        return asks ? answer(object_of(c), true) : std::nullopt;
      }
      if (is_null(b))
        return answer(a, !equal);
      if (is_null(a))
        return answer(b, !equal);
      return {};
    }

    auto Checker::split(const Expr *e) -> Split
    {
      if (!m_state.reachable)
        return {m_state, m_state};
      const Expr *inner = e->IgnoreParenImpCasts();
      if (const auto *c = dyn_cast<ExprWithCleanups>(inner))
        inner = c->getSubExpr()->IgnoreParenImpCasts();
      if (const auto *c = dyn_cast<CXXRewrittenBinaryOperator>(inner)) // p != nullptr is !(p == nullptr).
        inner = c->getSemanticForm()->IgnoreParenImpCasts();
      if (const auto *u = dyn_cast<UnaryOperator>(inner); u && u->getOpcode() == UO_LNot)
      {
        Split way = split(u->getSubExpr());
        std::swap(way.yes, way.no);
        return way;
      }
      if (const auto *b = dyn_cast<BinaryOperator>(inner); b && b->isLogicalOp())
      {
        const bool both = b->getOpcode() == BO_LAnd;
        Split first = split(b->getLHS());
        m_state = both ? first.yes : first.no;
        Split second = split(b->getRHS());
        join(both ? second.no : second.yes, both ? first.no : first.yes);
        return second;
      }
      rvalue(e);
      Split way{m_state, m_state};
      if (const auto found = null_test(inner))
        (found->second ? way.yes : way.no).full.insert(found->first);
      return way;
    }

    // A whole condition, and the end of the temporaries in it.
    auto Checker::decide(const Expr *condition) -> Split
    {
      const auto from = m_temporaries.size();
      Split way = split(condition);
      const std::vector<const Root *> all = m_temporaries;
      for (State *s : {&way.yes, &way.no})
      {
        m_temporaries = all;
        m_state = std::move(*s);
        end_temporaries(from, condition->getEndLoc());
        *s = std::move(m_state);
      }
      return way;
    }

    auto Checker::test(const Expr *condition) -> Test
    {
      if (!condition)
        return Test::Always;
      Split way = decide(condition);
      m_state = std::move(way.yes);
      m_else = std::move(way.no);
      bool value = false;
      if (condition->isValueDependent() || !condition->EvaluateAsBooleanCondition(value, m_ctx))
        return Test::Either;
      return value ? Test::Always : Test::Never;
    }

    // Walks one round of a loop. Paths that leave the loop go to `breaks`.
    auto Checker::visit_round(const Loop &loop, Breaks &breaks) -> void
    {
      const auto end = loop.stmt->getEndLoc();
      const auto check = [&] {
        if (!m_state.reachable)
          return;
        m_else.reset();
        const Test t = loop.test();
        if (t == Test::Always)
          return;
        State stay = m_state;
        if (m_else)
          m_state = std::move(*m_else);
        leave_scopes(breaks.scopes, end);
        breaks.states.push_back(std::move(m_state));
        m_state = std::move(stay);
        if (t == Test::Never)
          m_state.reachable = false;
      };

      open_scope();
      if (!loop.body_first)
        check();
      breaks.body_scopes = m_scopes.size();
      open_scope();
      if (loop.variable && m_state.reachable)
        declare(loop.variable);
      visit(loop.body);
      close_scope(end);
      for (State &c : breaks.continues)
        merge(std::move(c));
      if (loop.next)
        visit(loop.next);
      if (loop.body_first)
        check();
      close_scope(end);
    }

    auto Checker::visit_loop(const Loop &loop) -> void
    {
      // Everything made in a finished round is renamed to one stand-in per place in the source. The stand-in
      // has ended if any borrow it stands for has. That keeps the number of borrows finite.
      using RootKey = std::tuple<std::string, unsigned, const void *, bool>;
      using LoanKey = std::tuple<const Root *, bool, std::vector<const FieldDecl *>, bool, bool, bool, bool, Position,
                                 bool, unsigned>;
      std::map<RootKey, const Root *> old_roots;
      std::map<LoanKey, int> old_loans;

      const auto finish_round = [&](size_t first_root, int first_loan) {
        std::map<const Root *, const Root *> roots;
        for (size_t i = first_root, n = m_roots.size(); i < n; ++i)
        {
          const Root *root = m_roots[i].get();
          const Root *&old =
              old_roots[{root->name, root->loc.getRawEncoding(), root->type.getAsOpaquePtr(), root->is_ref}];
          if (!old)
          {
            Root *copy = new_root(root->name, root->type, root->is_ref, root->loc);
            copy->parts = root->parts;
            old = copy;
          }
          roots[root] = old;
        }
        const auto root_now = [&](const Root *root) {
          const auto it = roots.find(root);
          return it == roots.end() ? root : it->second;
        };
        std::map<int, int> loans;
        for (int id = first_loan, n = static_cast<int>(m_loans.size()); id < n; ++id)
        {
          Loan loan = m_loans[id];
          loan.place.root = root_now(loan.place.root);
          const auto [it, added] =
              old_loans.emplace(LoanKey{loan.place.root, loan.place.deref, loan.place.path, loan.mut, loan.captured,
                                        loan.keeps, loan.elements, loan.position, loan.kept, loan.loc.getRawEncoding()},
                                static_cast<int>(m_loans.size()));
          if (added)
            m_loans.push_back(loan);
          loans[id] = it->second;
        }
        const auto loan_now = [&](int id) {
          const auto it = loans.find(id);
          return it == loans.end() ? id : it->second;
        };
        const auto ids_now = [&](const Ids &ids) {
          Ids out;
          for (const int id : ids)
            out.insert(loan_now(id));
          return out;
        };

        State now;
        now.reachable = m_state.reachable;
        for (const auto &[root, v] : m_state.values)
        {
          Value &to = now.values[root_now(root)];
          add(to.outer, ids_now(v.outer));
          for (const auto &[slot, ids] : v.slots)
            add(to.slots[slot], ids_now(ids));
        }
        now.made = ids_now(m_state.made);
        for (const auto &[id, how] : m_state.ended)
          now.ended.emplace(loan_now(id), how);
        for (const auto &[place, where] : m_state.moved)
          if (!roots.count(place.root))
            now.moved.emplace(place, where);
        for (const Place &place : m_state.full)
          if (!roots.count(place.root))
            now.full.insert(place);
        m_state = std::move(now);
      };

      // What decides whether another round could find anything new.
      const auto size = [](const State &state) {
        size_t n = state.values.size() + state.made.size() + state.ended.size() + 2 * state.moved.size();
        n -= llvm::count_if(state.moved, [](const auto &m) { return m.second.last; }); // This only ever gets lost.
        n -= state.full.size(); // The only one that shrinks from round to round.
        for (const auto &[_, v] : state.values)
        {
          n += v.outer.size() + v.slots.size();
          for (const auto &[_, ids] : v.slots)
            n += ids.size();
        }
        return n;
      };

      prune(m_state);
      State head = m_state;
      const auto diagnostics = m_unit.results.diagnostics.size();
      const auto trusted = m_unit.results.trusted.size();
      const auto log = m_log.size();
      const auto seen = m_unit.results.seen;
      const auto reported = m_reported;
      for (int rounds = 0;; ++rounds)
      {
        const auto first_root = m_roots.size();
        const int first_loan = static_cast<int>(m_loans.size());
        Breaks breaks{{}, m_scopes.size(), true, {}, 0};
        m_breaks.push_back(&breaks);
        visit_round(loop, breaks);
        m_breaks.pop_back();

        prune(m_state);
        finish_round(first_root, first_loan);
        const auto before = size(head);
        join(head, m_state); // Only ever adds.
        if (size(head) == before)
        {
          m_state = State{};
          m_state.reachable = false;
          for (State &b : breaks.states)
            merge(std::move(b));
          return;
        }
        if (rounds == 100)
        {
          unsupported(loop.stmt, "a loop this complicated");
          m_state.reachable = false;
          return;
        }
        // Only the last round, which starts from everything possible, is reported.
        m_unit.results.diagnostics.resize(diagnostics);
        m_unit.results.trusted.resize(trusted);
        m_unit.results.seen = seen;
        m_reported = reported;
        m_log.resize(log);
        m_state = head;
      }
    }

    // Every function called directly by an expression.
    auto calls_in(const Expr *e) -> std::vector<const FunctionDecl *>
    {
      struct Calls : RecursiveASTVisitor<Calls>
      {
        std::vector<const FunctionDecl *> found;

        auto VisitCallExpr(CallExpr *c) -> bool
        {
          if (c->getDirectCallee())
            found.push_back(c->getDirectCallee());
          return true;
        }
      } calls;

      calls.TraverseStmt(const_cast<Expr *>(e));
      return calls.found;
    }

    auto Checker::visit_range_for(const CXXForRangeStmt *s) -> void
    {
      open_scope();
      if (s->getInit())
        visit(s->getInit());
      const Expr *over = s->getRangeInit();
      std::vector<const Expr *> views;
      if (const Expr *e = viewed(over, views))
      {
        over = e;
        m_visited.insert(views.begin(), views.end());
      }
      const auto loc = over->getExprLoc();
      const QualType type = over->getType();
      const CXXRecordDecl *r = record_of(type);
      const auto *begin = dyn_cast_or_null<DeclStmt>(s->getBeginStmt());
      const bool array = m_ctx.getAsConstantArrayType(type) != nullptr;
      // A list is either written here, and lives as long as the loop, or a parameter. The caller keeps the elements of
      // a parameter for a moment only, and nothing tells it that the result may borrow them, so they end with the
      // function.
      const bool list = std_name(r) == "initializer_list";
      const auto *named = dyn_cast<DeclRefExpr>(over->IgnoreParenImpCasts());
      const bool written = list && isa<CXXStdInitializerListExpr>(over->IgnoreParenImpCasts()->IgnoreImplicit());
      const bool given = list && named && isa<ParmVarDecl>(named->getDecl());
      if (r && begin && m_unit.profile_of(r) != Profile::System && check_type(type, loc))
      {
        visit_own_range(s);
        close_scope(s->getEndLoc());
        return;
      }
      if (!begin ||
          (!array && (!r || (!listed(Names::WalkedByFor, std_name(r)) && !is_table(r) && !written && !given))))
      {
        unsupported(s, "a range-based for over this type");
        m_state.reachable = false;
        close_scope(s->getEndLoc());
        return;
      }
      if (list ? check_type(elements_of(r)[0], loc, false) : check_type(type, loc))
      {
        // A container is borrowed until the loop ends, mutably if the loop variable can change it. A view is
        // copied, as its iterators are.
        const bool wide = is_mutable_span(type);
        const bool view = !array && !list && is_view(r) && !wide;
        const bool mut = mutable_target(s->getLoopVariable()->getType());
        const auto from = m_temporaries.size();
        Result range = eval(over);
        Value held;
        if (!view)
          held.outer = borrow(range, mut, loc, wide);
        held.slots = fit(view ? load(range, loc).slots : range.value.slots, type, type);
        const Root *root = new_root("the range", type, !view, loc);
        m_scopes.back().push_back(root);
        m_state.values[root] = std::move(held);
        end_temporaries(from, loc);
        m_ranges[cast<VarDecl>(begin->getSingleDecl())] = {root, view, mut && !view};

        Loop loop{s, {}, s->getBody()};
        loop.test = [&, root, view, wide] {
          const Value v = m_state.values[root];
          alive(view ? all_of(v.slots) : v.outer, loc);
          if (wide)
            alive(all_of(v.slots), loc);
          return Test::Either;
        };
        // The loop variable is made anew each round, after the test.
        loop.variable = s->getLoopVariable();
        visit_loop(loop);
      }
      close_scope(s->getEndLoc());
    }

    // A range-based for over a class of this project, by its own begin() and end().
    auto Checker::visit_own_range(const CXXForRangeStmt *s) -> void
    {
      const Expr *over = s->getRangeInit();
      const auto loc = over->getExprLoc();
      const auto *begin = cast<VarDecl>(cast<DeclStmt>(s->getBeginStmt())->getSingleDecl());
      const auto *end = cast<VarDecl>(cast<DeclStmt>(s->getEndStmt())->getSingleDecl());
      const auto method_in = [](const Expr *e) -> const CXXMethodDecl * {
        const auto *call = e ? dyn_cast<CXXMemberCallExpr>(e->IgnoreImplicit()) : nullptr;
        return call ? call->getMethodDecl() : nullptr;
      };
      const CXXMethodDecl *first = method_in(begin->getInit());
      const CXXMethodDecl *last = method_in(end->getInit());
      if (!first || !last || !relied_on(first) || !relied_on(last))
        return unsupported(s, "a range-based for whose begin() or end() is not a Strict or Trusted method");

      // Pointers and the library's own iterators have nothing that says where they stop, so somebody has to vouch
      // that end() belongs to begin(). An end() that is not const runs after begin(), and could undo it.
      const bool follows = begin->getType()->isPointerType() || in_std(record_of(begin->getType()));
      if (follows && !vouched(last, true))
        return unsupported(s, "a range-based for whose end() is not one trusted statement");
      if (!follows && !last->isConst())
        return unsupported(s, "a range-based for whose end() is not const");

      const auto from = m_temporaries.size();
      Result range = eval(over);
      Value held;
      held.outer = borrow(range, !first->isConst(), loc);
      held.slots = range.value.slots;
      const Root *root = new_root("the range", over->getType(), true, loc);
      m_scopes.back().push_back(root);
      m_state.values[root] = std::move(held);
      end_temporaries(from, loc);
      m_vars[cast<VarDecl>(cast<DeclStmt>(s->getRangeStmt())->getSingleDecl())] = root;

      // Pointers and the library's own iterators are followed here and nowhere else, because this loop is known
      // to stop at end(). Other iterators are ordinary classes, with operators that are ordinary functions.
      const QualType type = begin->getType();
      const std::string library = std_name(record_of(type));
      const bool plain = type->isPointerType() || listed(Names::WalkingPointer, library);
      const Root *it = nullptr;
      if (plain)
      {
        it = new_root("the range", type, false, loc);
        m_vars[begin] = it;
        m_scopes.back().push_back(it);
        const auto temporaries = m_temporaries.size();
        m_iterator = Iterator::Followed;
        m_state.values[it].slots = fit(rvalue(begin->getInit()).slots, begin->getInit()->getType(), type);
        end_temporaries(temporaries, loc);
        const QualType element = s->getLoopVariable()->getInit()->IgnoreImplicit()->getType();
        m_ranges[begin] = {it, true, !element.isConstQualified(), root};
      }
      else
      {
        for (const Expr *e : {s->getCond(), s->getInc()})
          for (const FunctionDecl *f : calls_in(e))
            if (!relied_on(f))
              return unsupported(s, "a range-based for whose iterator is not Strict or Trusted");
        declare(begin);
        it = m_vars[begin];
        declare(end);
      }
      Loop loop{s, {}, s->getBody()};
      loop.test = [this, it, loc, plain, s] {
        if (!plain)
          return test(s->getCond());
        alive(all_of(m_state.values[it].slots), loc);
        return Test::Either;
      };
      loop.variable = s->getLoopVariable();
      if (!plain)
        loop.next = s->getInc();
      visit_loop(loop);
    }

    // `*it` for the hidden iterator of a range-based for: an element of the range, like `range[i]`.
    auto Checker::range_element(const Expr *e) -> std::optional<Result>
    {
      const Expr *it = nullptr;
      if (const auto *u = dyn_cast<UnaryOperator>(e); u && u->getOpcode() == UO_Deref)
        it = u->getSubExpr();
      if (const auto *c = dyn_cast<CXXOperatorCallExpr>(e); c && c->getOperator() == OO_Star && c->getNumArgs() == 1)
        it = c->getArg(0);
      const auto *ref = it ? dyn_cast<DeclRefExpr>(it->IgnoreParenImpCasts()) : nullptr;
      const auto *var = ref ? dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
      const auto found = var ? m_ranges.find(var) : m_ranges.end();
      if (found == m_ranges.end())
        return std::nullopt;
      const auto [root, view, mut, over] = found->second;
      const auto loc = e->getExprLoc();
      Result out;
      if (!e->isGLValue())
      {
        unsupported(e, "a range whose elements are made on the fly");
        return out;
      }
      out.glvalue = true;
      out.read_only = !mut;
      Ids inside = all_of(contents(root));
      if (view)
      {
        out.value.outer = inside;
        if (over)
          add(inside, all_of(contents(over)));
      }
      else
      {
        Result self;
        self.glvalue = true;
        self.place = Place{root, true, {}};
        self.value.outer = m_state.values[root].outer;
        out.value.outer = borrow(self, false, loc, true);
        if (is_mutable_span(root->type))
          add(out.value.outer, inside);
        out.upgrade = Place{root, true, {}};
        out.upgrade_loan = static_cast<int>(m_loans.size()) - 1;
      }
      for (const auto &slot : slots_of(e->getType()))
        out.value.slots[slot] = inside;
      return out;
    }

    // ---- Iterators --------------------------------------------------------------------------------
    //
    // An iterator of a vector, a string, a map or a set is a borrow of a position in it. It ends when the container may
    // have changed, but not when only an element has. What the library does not check is where it stands, so `*it` and
    // `++it` need a comparison with end() first. That is tracked like a unique_ptr that may be empty.
    //
    // They can only be local variables, and only be used as below. eval() refuses them everywhere else.

    auto Checker::refuse_iterator(const Expr *e, const std::string &why) -> void
    {
      m_unit.error(e->getExprLoc(), "unknown-library", why);
    }

    // Looks through what the compiler puts around an iterator, such as a conversion to a const_iterator.
    auto Checker::bare_iterator(const Expr *e) -> const Expr *
    {
      for (;;)
      {
        m_visited.insert(e);
        const Expr *next = nullptr;
        if (const auto *p = dyn_cast<ParenExpr>(e))
          next = p->getSubExpr();
        else if (const auto *c = dyn_cast<ImplicitCastExpr>(e))
          next = c->getSubExpr();
        else if (const auto *m = dyn_cast<MaterializeTemporaryExpr>(e))
          next = m->getSubExpr();
        else if (const auto *b = dyn_cast<CXXBindTemporaryExpr>(e))
          next = b->getSubExpr();
        else if (const auto *w = dyn_cast<ExprWithCleanups>(e))
          next = w->getSubExpr();
        else if (const auto *k = dyn_cast<CXXConstructExpr>(e); k && k->getNumArgs() != 0)
        {
          next = k->getArg(0);
          for (unsigned i = 1; i < k->getNumArgs(); ++i)
            if (!isa<CXXDefaultArgExpr>(k->getArg(i)))
              return e;
        }
        if (!next || !is_position(next->getType()))
          return e;
        e = next;
      }
    }

    // The local variable that an iterator expression names, or null.
    auto Checker::iterator_named(const Expr *e) -> const Root *
    {
      const auto *ref = dyn_cast<DeclRefExpr>(bare_iterator(e));
      const auto *v = ref ? dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
      const auto it = v && !v->hasGlobalStorage() && !m_ranges.count(v) ? m_vars.find(v) : m_vars.end();
      return it != m_vars.end() && !it->second->is_ref && is_position(it->second->type) ? it->second : nullptr;
    }

    // The container an iterator belongs to, if it can only be one.
    auto Checker::container_of(const Value &v) -> std::optional<Place>
    {
      std::optional<Place> found;
      for (const int id : all_of(v.slots))
        if (id >= 0 && m_loans[id].position != Position::None)
        {
          const Place &p = m_loans[id].place;
          if (found && (*found < p || p < *found))
            return std::nullopt;
          found = p;
        }
      return found;
    }

    // True for what can only be end().
    auto Checker::is_end(const Value &v) -> bool
    {
      const Ids ids = all_of(v.slots);
      return container_of(v) &&
             llvm::none_of(ids, [&](int id) { return id >= 0 && m_loans[id].position == Position::Some; });
    }

    // Every iterator of this container. They stay valid when only its elements change.
    auto Checker::positions_in(const Place &p) -> Ids
    {
      Ids ids;
      for (const int id : m_state.made)
        if (m_loans[id].position != Position::None && !(m_loans[id].place < p) && !(p < m_loans[id].place))
          ids.insert(id);
      return ids;
    }

    auto Checker::make_position(const Place &p, const Ids &through, Position kind, QualType type, SourceLocation loc)
        -> Value
    {
      const int id = lend(p, false, loc);
      m_loans[id].position = kind;
      Ids ids = through;
      ids.insert(id);
      Value v;
      for (const auto &slot : slots_of(type))
        v.slots[slot] = ids;
      return v;
    }

    // Every variable gets borrows of its own, so that `it = v.erase(it)` can tell them from those of others.
    auto Checker::keep_position(Value v, SourceLocation loc) -> Value
    {
      std::map<int, int> own;
      for (auto &[_, ids] : v.slots)
      {
        Ids now;
        for (const int id : ids)
        {
          if (id < 0 || m_loans[id].position == Position::None)
          {
            now.insert(id);
            continue;
          }
          if (!own.count(id))
          {
            const Loan old = m_loans[id];
            const int fresh = lend(old.place, false, loc);
            m_loans[fresh].position = old.position;
            m_loans[fresh].kept = true;
            own[id] = fresh;
          }
          now.insert(own[id]);
        }
        ids = std::move(now);
      }
      return v;
    }

    // The container of a call like v.begin() or v.erase(it).
    auto Checker::eval_container(const Expr *e) -> std::optional<Result>
    {
      const std::string name = std_name(record_of(e->IgnoreParenImpCasts()->getType()));
      if (e->getType()->isPointerType() ||
          (name != "vector" && name != "basic_string" && !is_table(record_of(e->IgnoreParenImpCasts()->getType()))))
      {
        refuse_iterator(e, "only iterators of a std::vector, a std::string, a map or a set can be checked. Use a "
                           "range-based for");
        return std::nullopt;
      }
      if (!check_type(e->getType(), e->getExprLoc()))
        return std::nullopt;
      Result r = eval(e);
      if (r.place && r.glvalue && !r.part && !r.read_only && !r.must_be_static)
        return r;
      if (m_state.reachable)
        refuse_iterator(e, std::string(UNNAMED_CONTAINER) +
                               " can be checked. Give it one first, as in "
                               "auto &items = locked->items. Or use a function that takes the whole container, such as "
                               "std::ranges::any_of, or sort_unique of Auxid");
      return std::nullopt;
    }

    auto Checker::need_element(const Expr *at, const Root *it, bool full) -> void
    {
      if (full)
        return;
      m_unit.error(at->getExprLoc(), "maybe-empty",
                   "'" + it->name +
                       "' may be at the end, and the library may not notice. Compare it with end() of the "
                       "same container first");
      m_state.full.insert(Place{it, false, {}}); // Once is enough.
    }

    // `keep`: the variable that gets the result of `it = v.erase(it)`. Its borrow goes on.
    auto Checker::eval_erase(const CXXMemberCallExpr *c, const Root *keep) -> Value
    {
      std::vector<const Expr *> args;
      for (const Expr *a : c->arguments())
        if (!isa<CXXDefaultArgExpr>(a))
          args.push_back(a);
      if (args.empty() || args.size() > 2 ||
          !llvm::all_of(args, [](const Expr *a) { return is_position(a->getType()); }))
      {
        refuse_iterator(c, "this way to call erase() cannot be checked");
        return {};
      }
      const auto loc = c->getExprLoc();
      std::optional<Result> self;
      std::vector<Value> at;
      unordered(args.size() + 1, c, [&](size_t i) {
        if (i == 0)
          self = eval_container(object_of(c));
        else
        {
          // What an algorithm leaves behind is gone at once.
          const Expr *outer = std::exchange(m_erased, args.size() == 2 && i == 1 ? bare_iterator(args[0]) : nullptr);
          at.push_back(eval_position(args[i - 1], false));
          m_erased = outer;
        }
      });
      if (!self || !m_state.reachable)
        return {};
      const Place place = *self->place;
      for (size_t i = 0; i < at.size(); ++i)
      {
        const auto from = container_of(at[i]);
        if (!from || *from < place || place < *from)
        {
          refuse_iterator(args[i], "it is not clear that this iterator belongs to '" + describe(place) + "'");
          return {};
        }
      }
      if (at.size() == 2 && !is_end(at[1]))
      {
        refuse_iterator(args[1], "nothing checks that this comes after the first iterator. Only end() is known to");
        return {};
      }
      if (at.size() == 1)
      {
        if (const Root *it = iterator_named(args[0]))
          need_element(c, it, at[0].full);
        else
          refuse_iterator(args[0], "this may be end(), which has no element to erase. Give the iterator a name, and "
                                   "compare it with end() first");
      }
      for (const Value &v : at)
        alive(v, loc);

      Ids own;
      if (keep)
      {
        for (const int id : all_of(m_state.values[keep].slots))
          if (id >= 0 && m_loans[id].position != Position::None)
            own.insert(id);
        for (const auto &[root, v] : m_state.values)
          if (root != keep)
            for (const int id : all_of(v.slots))
              if (own.count(id)) // Someone else has it too, and that one ends.
                keep = nullptr;
      }
      const Ids outer = std::exchange(m_spared, keep ? own : Ids{});
      access(place, true, EndedBy::MutableBorrow, loc);
      m_spared = outer;
      if (keep)
      {
        Value same;
        same.slots = m_state.values[keep].slots;
        return same;
      }
      return make_position(place, self->value.outer, Position::Some, c->getType(), loc);
    }

    // container.insert(position, value), or container.insert(position, first, last)
    auto Checker::eval_insert(const CXXMemberCallExpr *c) -> Value
    {
      const auto loc = c->getExprLoc();
      const auto args = given_to(c, 0);
      const bool range = args.size() == 3 && is_position(args[1]->getType()) && is_position(args[2]->getType());
      const auto *r =
          dyn_cast_or_null<ClassTemplateSpecializationDecl>(record_of(object_of(c)->IgnoreParenImpCasts()->getType()));
      const std::string name = std_name(r);
      if ((name != "vector" && name != "basic_string") || (args.size() != 2 && !range) ||
          !is_position(args[0]->getType()))
      {
        refuse_iterator(c, "this way to call insert() cannot be checked");
        return {};
      }
      const QualType element = elements_of(r)[0];
      const QualType given = range ? element_at(args[1]->getType()) : args[1]->getType();
      if (!slots_of(element).empty() ||
          (!same_type(given, element) && !(element->isArithmeticType() && given->isArithmeticType())))
      {
        refuse_iterator(c, "insert() is only known for elements of the same type, which hold no borrows");
        return {};
      }
      m_unit.need_library_arithmetic(c->getMethodDecl(), loc);
      std::optional<Result> self;
      std::vector<Value> held;
      unordered(args.size() + 1, c, [&](size_t i) {
        if (i == 0)
          self = eval_container(object_of(c));
        else
          held.push_back(i == 1 || range ? eval_position(args[i - 1], false) : eval_given(args[i - 1]));
      });
      if (!self || !m_state.reachable)
        return {};
      const Place place = *self->place;
      const auto at = container_of(held[0]);
      if (!at || *at < place || place < *at)
      {
        refuse_iterator(args[0], "it is not clear that this iterator belongs to '" + describe(place) + "'");
        return {};
      }
      if (range && !range_in(held[1], held[2]))
      {
        refuse_iterator(args[1], "these two have to be an iterator and end() of one container");
        return {};
      }
      alive(held[0], loc);
      access(place, true, EndedBy::MutableBorrow, loc);
      for (size_t i = 1; i < held.size(); ++i)
        alive(held[i], loc);
      return make_position(place, self->value.outer, Position::Some, c->getType(), loc);
    }

    auto Checker::refuse_algorithm(const Expr *e, const Algorithm &a, const std::string &why) -> Value
    {
      refuse_iterator(e, "'std::" + a.name + "' cannot be checked here, because " + why);
      return {};
    }

    // Evaluates the container, in one step, or the two iterators, in two.
    auto Checker::eval_range(const Algorithm &a, size_t step, std::vector<Value> &held) -> void
    {
      if (!a.whole)
        return held.push_back(eval_position(a.range[step], false));
      const auto loc = a.whole->getExprLoc();
      auto self = eval_container(a.whole);
      if (!self)
        return held.resize(held.size() + 2);
      const Ids through = self->value.outer;
      const Place place = *self->place;
      const QualType type =
          type_in(cast<ClassTemplateSpecializationDecl>(record_of(a.whole->getType())), "const_iterator");
      borrow(*self, false, loc, true);
      held.push_back(make_position(place, through, Position::Some, type, loc));
      held.push_back(make_position(place, through, Position::End, type, loc));
    }

    // The container, if these are an iterator and end() of one.
    auto Checker::range_in(const Value &first, const Value &last) -> std::optional<Place>
    {
      const auto place = container_of(first);
      const auto until = container_of(last);
      return place && until && !(*place < *until) && !(*until < *place) && is_end(last) ? place : std::nullopt;
    }

    // Something else that an algorithm only reads.
    auto Checker::eval_given(const Expr *e) -> Value
    {
      Result r = eval(e);
      Value v;
      v.slots = r.value.slots;
      if (r.glvalue)
        v.outer = borrow(r, false, e->getExprLoc());
      else
        v = load(r, e->getExprLoc());
      return v;
    }

    // std::accumulate(first, last, start), and the same with a lambda.
    auto Checker::eval_accumulate(const CallExpr *c, const Algorithm &a) -> Value
    {
      const auto refuse = [&](const std::string &why) { return refuse_algorithm(c, a, why); };
      if (a.whole || a.rest.empty() || a.rest.size() > 2)
        return refuse("the validator only knows it with a first iterator, end(), a start and a lambda");
      const QualType total = a.rest[0]->getType().getNonReferenceType().getCanonicalType().getUnqualifiedType();
      const bool number = total->isArithmeticType();
      if (!number && std_name(record_of(total)) != "basic_string")
        return refuse("it is only known for numbers and strings");
      if (a.rest.size() == 1 && !(number ? a.element->isArithmeticType() : is_text(a.element)))
        return refuse("it would add elements by functions of their own");
      if (a.rest.size() == 2)
      {
        const CXXRecordDecl *r = record_of(a.rest[1]->getType());
        const CXXMethodDecl *op = r && r->isLambda() && !r->isGenericLambda() ? r->getLambdaCallOperator() : nullptr;
        const auto fits = [&](QualType x, QualType y) {
          return same_type(x, y) || (x.getNonReferenceType()->isArithmeticType() && y->isArithmeticType());
        };
        if (!op || !op->isConst() || op->getNumParams() != 2 || !fits(op->getReturnType(), total) ||
            !fits(op->getParamDecl(0)->getType(), total) || !fits(op->getParamDecl(1)->getType(), a.element) ||
            llvm::any_of(op->parameters(), [](const ParmVarDecl *p) { return mutable_target(p->getType()); }))
          return refuse("the lambda has to take the total and an element, change neither, and return the new total");
      }
      m_unit.need_library_arithmetic(c->getDirectCallee(), c->getExprLoc());
      std::vector<Value> held;
      unordered(2 + a.rest.size(), c, [&](size_t i) {
        if (i < 2)
          eval_range(a, i, held);
        else
          held.push_back(eval_given(a.rest[i - 2]));
      });
      if (!m_state.reachable)
        return {};
      if (!range_in(held[0], held[1]))
        return refuse("nothing checks that the two iterators are one of a container and its end()");
      if (held.size() == 4 && can_change(all_of(held[3].slots)))
        return refuse("the lambda changes something that it captured");
      for (const Value &v : held)
        alive(v, c->getExprLoc());
      return {};
    }

    // std::equal(a.begin(), a.end(), b.begin(), b.end())
    auto Checker::eval_equal(const CallExpr *c, const Algorithm &a) -> Value
    {
      const auto refuse = [&](const std::string &why) { return refuse_algorithm(c, a, why); };
      Algorithm b;
      if (a.whole && a.rest.size() == 1 && is_container(a.rest[0]))
        b.whole = a.rest[0];
      else if (!a.whole && a.rest.size() == 2 && is_position(a.rest[0]->getType()) && is_position(a.rest[1]->getType()))
        b.range = a.rest;
      else
        return refuse("it has to get two containers, or a first iterator and end() of both");
      b.element = b.whole ? type_in(cast<ClassTemplateSpecializationDecl>(record_of(b.whole->getType())), "value_type")
                          : element_at(b.range[0]->getType());
      if (!(a.element->isArithmeticType() && b.element->isArithmeticType()) &&
          !(is_text(a.element) && is_text(b.element)))
        return refuse("it would compare elements by functions of their own. It is only known for numbers and strings");
      std::vector<Value> held;
      const size_t steps = a.whole ? 1 : 2;
      unordered(2 * steps, c, [&](size_t i) { eval_range(i < steps ? a : b, i % steps, held); });
      if (!m_state.reachable)
        return {};
      if (!range_in(held[0], held[1]) || !range_in(held[2], held[3]))
        return refuse("nothing checks that the two iterators are one of a container and its end()");
      for (const Value &v : held)
        alive(v, c->getExprLoc());
      return {};
    }

    // std::copy, std::copy_if and std::transform, to the end of another container or over the elements themselves.
    auto Checker::eval_copying(const CallExpr *c, const Algorithm &a, bool alone) -> Value
    {
      const auto loc = c->getExprLoc();
      const auto refuse = [&](const std::string &why) { return refuse_algorithm(c, a, why); };
      const bool changes = a.name == "transform";
      if (a.rest.size() != (a.name == "copy" ? 1 : 2))
        return refuse("the validator only knows it with one container");
      if (!alone)
        return refuse("what it returns cannot be used. Make it a statement of its own");
      const Expr *out = a.rest[0]->IgnoreParenImpCasts()->IgnoreImplicit();
      const CallExpr *inserter = named_call(out, "back_inserter");
      const bool over = changes && !inserter && begins(a.rest[0]) && (a.whole || begins(a.range[0]));
      if (!inserter && !over)
        return refuse(changes ? "nothing checks that there is room for the results. Use std::back_inserter, or begin() "
                                "of the same container for both"
                              : "nothing checks that there is room for the copies. Use std::back_inserter");
      const Expr *into = inserter ? inserter->getArg(0) : nullptr;
      if (into && !is_container(into))
        return refuse("only a std::vector or a std::string can grow this way");
      if (into && is_table(record_of(into->getType())))
        return refuse("only a std::vector or a std::string can grow this way");
      const QualType to =
          into ? elements_of(record_of(into->getType()))[0] : element_at(a.rest[0]->getType()).getUnqualifiedType();
      QualType from = a.element;
      if (a.rest.size() == 2)
      {
        if (const std::string why = calls_for_each(a.rest[1], a.element, 1, !changes); !why.empty())
          return refuse(why);
        const CXXRecordDecl *r = record_of(a.rest[1]->getType());
        const CXXMethodDecl *op = r->getLambdaCallOperator();
        if (r->isGenericLambda() || mutable_target(op->getParamDecl(0)->getType()))
          return refuse("the lambda could change an element. Give it a const reference");
        if (changes)
          from = op->getReturnType().getNonReferenceType();
      }
      if (!slots_of(to).empty() || !(same_type(from, to) || (from->isArithmeticType() && to->isArithmeticType())))
        return refuse("it is only known for elements of the same type, which hold no borrows");
      std::set<const Type *> seen;
      if (over && !moves_plainly(to, seen))
        return refuse("it would assign elements by functions of their own");
      m_unit.need_library_arithmetic(c->getDirectCallee(), loc);

      const int outer_call = m_call;
      std::vector<Value> held;
      std::optional<Result> self;
      Value start;
      const size_t steps = a.whole ? 1 : 2;
      unordered(steps + a.rest.size(), c, [&](size_t i) {
        if (i < steps)
          return eval_range(a, i, held);
        if (i > steps)
          return held.push_back(eval_given(a.rest[1]));
        if (inserter)
        {
          m_visited.insert(inserter);
          self = eval_container(into);
        }
        else
          start = eval_position(a.rest[0], false);
      });
      if (!m_state.reachable || (inserter && !self))
        return {};
      const auto place = range_in(held[0], held[1]);
      if (!place)
        return refuse("nothing checks that the two iterators are one of a container and its end()");
      if (held.size() == 3 && can_change(all_of(held[2].slots)))
        return refuse("the lambda changes something that it captured");
      m_call = m_calls++;
      if (inserter)
        held.push_back({borrow(*self, true, loc), {}});
      else
      {
        const auto same = container_of(start);
        if (!same || *same < *place || *place < *same)
          return refuse("nothing checks that there is room for the results in another container");
        alive(start, loc);
        const Ids spared = std::exchange(m_spared, positions_in(*place));
        access(*place, true, EndedBy::MutableBorrow, loc, false);
        m_spared = spared;
      }
      for (const Value &v : held)
        alive(v, loc);
      m_call = outer_call;
      return {};
    }

    // Library functions that go through a container, or from an iterator to the end. `std::nullopt` if this is no such
    // call. `alone`: it is a statement, so nobody uses the result.
    auto Checker::eval_algorithm(const CallExpr *c, bool alone) -> std::optional<Value>
    {
      const auto called = algorithm_in(c);
      if (!called)
        return std::nullopt;
      const Algorithm &a = *called;
      const std::string &name = a.name;
      const auto loc = c->getExprLoc();
      const auto refuse = [&](const std::string &why) { return refuse_algorithm(c, a, why); };
      if (!a.whole && a.range.size() < 2)
        return refuse("the validator only knows it with a first iterator, and end()");
      if (a.element.isNull())
        return refuse("the validator does not know this container");
      if (name == "accumulate")
        return eval_accumulate(c, a);
      if (name == "equal")
        return eval_equal(c, a);
      if (name == "copy" || name == "copy_if" || name == "transform")
        return eval_copying(c, a, alone);
      const AlgorithmRow *row = algorithm_row(name);
      if (!row)
        return refuse("the validator has no rule for what it does with iterators");
      if (record_of(c->getType()) && !is_position(c->getType()) && !alone)
        return refuse("what it returns cannot be used. Make it a statement of its own");
      if (row->empties && c != m_erased && holds_promise(a.element))
        return refuse(
            "it leaves elements at the end that were moved from, and an AU_INVARIANT of their class says that "
            "they are not empty. Use std::erase_if(items, condition), or give the result to erase() at once, "
            "as in items.erase(std::" +
            name + "(...), items.end())");
      auto [third, writes, sorts, empties] = *row;

      // Sorting, and finding the least or greatest, by a comparison of its own, or by one member.
      const QualType element = a.element;
      QualType key = element;
      std::vector<const Expr *> rest = a.rest;
      bool compares = false;
      if ((sorts || name == "min_element" || name == "max_element") && !rest.empty())
      {
        if (is_natural_order(rest[0]))
        {
          if (rest.size() == 2)
          {
            const FieldDecl *member = member_named(rest[1], element);
            if (!member)
              return refuse("the validator only knows a member of the elements here, as in &Person::id");
            key = member->getType();
          }
          if (rest.size() <= 2)
            rest.clear();
        }
        else
        {
          compares = true;
          third = Takes::Callable;
        }
      }
      if (rest.size() != (third == Takes::Nothing ? 0 : 1))
        return refuse("the validator only knows it with " +
                      std::string(a.whole ? "a container" : "a first iterator, end()") +
                      std::string(third == Takes::Nothing ? ""
                                  : third == Takes::Value ? ", and a value"
                                                          : ", and a lambda"));

      // The library compares and moves elements by code that nobody has looked at, unless it is its own.
      const bool plain = key->isArithmeticType() || is_text(key) ||
                         (third == Takes::Nothing && is_sortable(record_of(key.getNonReferenceType())));
      std::set<const Type *> seen;
      const bool moves = !writes || element->isArithmeticType() || is_text(element) || moves_plainly(element, seen);
      if (third != Takes::Callable && name != "distance")
      {
        if ((!plain && name != "reverse") || !moves)
          return refuse("it would compare or move elements by functions of their own. It is only known for numbers and "
                        "strings");
        if (sorts && key->isFloatingType())
          return refuse("a NaN among the elements could make it leave the container");
      }
      if (third == Takes::Value)
      {
        const QualType t = rest[0]->getType().getNonReferenceType();
        if (element->isArithmeticType() ? !t->isArithmeticType() : !is_text(t) && !t->isArrayType())
          return refuse("the value is of another kind than the elements");
        if (writes && !same_type(t, element))
          return refuse("the value is of another type than the elements");
        if (writes && !slots_of(element).empty())
          return refuse("it changes elements that hold borrows");
        forbid_strings(rest, loc);
      }
      bool changes = writes;
      if (third == Takes::Callable)
      {
        if (const std::string why = calls_for_each(rest[0], element, compares ? 2 : 1); !why.empty())
          return refuse(why);
        const CXXRecordDecl *r = record_of(rest[0]->getType());
        const CXXMethodDecl *op = r->getLambdaCallOperator();
        const bool edits = r->isGenericLambda() || llvm::any_of(op->parameters(), [](const ParmVarDecl *p) {
                             return mutable_target(p->getType());
                           });
        changes |= !element.isConstQualified() && edits;
        if (compares && edits)
          return refuse("the comparison could change an element. Give it const references");
        if (compares && sorts && !is_order(op))
          return refuse("it may leave the container if the comparison contradicts itself. It is only known not to if "
                        "that compares the same part of both elements with < or >, as in a.id < b.id, and the part is "
                        "a whole number, an enum, a string or of an AU_SORTABLE class. After `if (a.id != b.id) return "
                        "a.id < b.id;`, the next "
                        "part may follow. Auxid's sort_by(items, comparison) takes any comparison");
        if (compares && sorts && !moves)
          return refuse("it would move elements by functions of their own");
      }

      const int outer_call = m_call;
      std::vector<Value> held;
      const size_t steps = a.whole ? 1 : 2;
      unordered(steps + rest.size(), c, [&](size_t i) {
        if (i < steps)
          eval_range(a, i, held);
        else
          held.push_back(eval_given(rest[i - steps]));
      });
      if (!m_state.reachable)
        return Value{};
      const auto place = container_of(held[0]);
      const auto until = container_of(held[1]);
      if (!place || !until || *place < *until || *until < *place)
        return refuse("it is not clear that both iterators belong to one container");
      if ((name != "distance" || a.whole || !is_index_position(a.range[0]->getType())) && !is_end(held[1]))
        return refuse("nothing checks that the second iterator comes after the first. Only end() is known to");
      if (third == Takes::Callable && can_change(all_of(held[2].slots)))
        return refuse("the lambda changes something that it captured");

      m_call = m_calls++;
      if (changes)
      {
        const Ids outer = std::exchange(m_spared, positions_in(*place));
        access(*place, true, EndedBy::MutableBorrow, loc, false);
        m_spared = outer;
      }
      for (const Value &v : held)
        alive(v, loc);
      m_call = outer_call;
      if (!is_position(c->getType()))
        return Value{};
      Ids through;
      for (const int id : all_of(held[0].slots))
        if (id < 0 || m_loans[id].position == Position::None)
          through.insert(id);
      return make_position(*place, through, Position::Some, c->getType(), loc);
    }

    // Whether this is an element or a member of one, or what a guard gives, as in `tasks[i].needs`. Such a container
    // has no name that iterators could belong to.
    auto is_part(const Expr *e) -> bool
    {
      for (int steps = 0; steps < 16; ++steps)
      {
        e = e->IgnoreParenImpCasts();
        if (const auto *m = dyn_cast<MemberExpr>(e))
          e = m->getBase();
        else
          return isa<CXXOperatorCallExpr, ArraySubscriptExpr>(e);
      }
      return false;
    }

    // An algorithm of std::ranges that only looks at the numbers or characters of a view, or of a class with a begin()
    // and end() that a range-based for could use, or at a vector that is a part of something, and gives a number or yes
    // or no. So no iterator of it gets out.
    // False if this is something else.
    auto Checker::eval_over_view(const CallExpr *c) -> bool
    {
      const auto *o = dyn_cast<CXXOperatorCallExpr>(c);
      if (!o || o->getOperator() != OO_Call)
        return false;
      const std::string name = object_called(o->getArg(0), "ranges");
      const auto args = given_to(c, 1);
      const AlgorithmRow *row = listed(Names::OverView, name) ? algorithm_row(name) : nullptr;
      if (!row || args.size() != 2)
        return false;
      const bool calls = row->takes == Takes::Callable;
      const auto loc = c->getExprLoc();
      const CXXRecordDecl *r = record_of(args[0]->getType());
      QualType element;
      const bool part = std_name(r) == "vector" && is_part(args[0]);
      if (is_view(r) || part)
        element = type_in(r, "value_type");
      else if (r && r->hasDefinition() && m_unit.profile_of(r) != Profile::System)
      {
        size_t found = 0;
        for (const CXXMethodDecl *m : r->methods())
        {
          if (!m->getDeclName().isIdentifier() || (m->getName() != "begin" && m->getName() != "end"))
            continue;
          // As in a range-based for: somebody has to vouch that end() belongs to begin().
          if (!relied_on(m) || !m->getReturnType()->isPointerType() || (m->getName() == "end" && !vouched(m, true)))
            return false;
          element = m->getReturnType()->getPointeeType();
          ++found;
        }
        if (found < 2)
          return false;
      }
      const bool text = part && !element.isNull() && is_text(element);
      if (element.isNull() || (!element->isArithmeticType() && !text && !(part && calls)) ||
          !check_type(args[0]->getType(), loc))
        return false;
      element = element.getUnqualifiedType();
      if (calls)
      {
        if (!calls_for_each(args[1], element, 1).empty())
          return false;
        const CXXRecordDecl *lambda = record_of(args[1]->getType());
        if (lambda->isGenericLambda() || mutable_target(lambda->getLambdaCallOperator()->getParamDecl(0)->getType()))
          return false;
      }
      else if (const QualType t = args[1]->getType().getNonReferenceType();
               text ? !is_text(t) && !t->isArrayType() : !t->isArithmeticType())
        return false;
      if (text && !calls)
        forbid_strings({args[1]}, loc);
      std::vector<Value> held;
      unordered(2, c, [&](size_t i) { held.push_back(eval_given(args[i])); });
      if (!m_state.reachable)
        return true;
      if (calls && can_change(all_of(held[1].slots)))
      {
        refuse_iterator(c, "'std::" + name +
                               "' cannot be checked here, because the lambda changes something that it "
                               "captured");
        return true;
      }
      for (const Value &v : held)
        alive(v, loc);
      return true;
    }

    // Everything whose value is an iterator. `alone`: it is a statement, so nobody uses the result.
    auto Checker::eval_position(const Expr *e, bool alone) -> Value
    {
      if (!m_state.reachable)
        return {};
      e = bare_iterator(e);
      const auto loc = e->getExprLoc();
      if (const Root *it = iterator_named(e))
      {
        Result r;
        r.place = Place{it, false, {}};
        r.glvalue = true;
        r.value.slots = m_state.values[it].slots;
        return load(std::move(r), loc);
      }

      if (const auto *o = dyn_cast<CXXOperatorCallExpr>(e); o && !algorithm_in(o))
      {
        const Root *it = iterator_named(o->getArg(0));
        const bool next = o->getOperator() == OO_PlusPlus;
        if (!it || !alone || (!next && o->getOperator() != OO_Equal))
        {
          refuse_iterator(e, next || o->getOperator() == OO_Equal
                                 ? "this can only be checked if it is a statement of its own"
                                 : "nothing checks where this iterator would be. Only ++it can be checked. To go "
                                   "elsewhere, use an index");
          return {};
        }
        const Place place{it, false, {}};
        if (next)
        {
          const Value now = eval_position(o->getArg(0), false);
          need_element(e, it, now.full);
          access(place, true, EndedBy::Write, loc);
          return {};
        }
        const Expr *from = bare_iterator(o->getArg(1));
        const auto *call = dyn_cast<CXXMemberCallExpr>(from);
        const bool erases = call && call->getMethodDecl() && in_std(call->getMethodDecl()) &&
                            call->getMethodDecl()->getNameAsString() == "erase" && call->getNumArgs() != 0 &&
                            iterator_named(call->getArg(0)) == it;
        const Ids before = all_of(m_state.values[it].slots);
        const auto errors = m_unit.results.diagnostics.size();
        Value v = erases ? eval_erase(call, it) : eval_position(from, false);
        if (!m_state.reachable)
          return {};
        if (!container_of(v))
        {
          m_state.values[it].slots.clear();
          if (m_unit.results.diagnostics.size() == errors)
            refuse_iterator(e, "it is not clear which container this iterator belongs to");
          return {};
        }
        if (!erases || all_of(v.slots) != before)
          v = keep_position(std::move(v), loc);
        access(place, true, EndedBy::Write, loc);
        m_state.values[it].slots = std::move(v.slots);
        if (v.full)
          m_state.full.insert(place);
        return {};
      }

      const auto *c = dyn_cast<CallExpr>(e);
      const FunctionDecl *f = c ? c->getDirectCallee() : nullptr;
      if (f && in_std(f))
      {
        const std::string name = f->getNameAsString();
        const auto *m = dyn_cast<CXXMemberCallExpr>(c);
        const Expr *of = m && m->getNumArgs() == 0 ? object_of(m) : !m && c->getNumArgs() == 1 ? c->getArg(0) : nullptr;
        const bool first = name == "begin" || name == "cbegin";
        if (of && (first || name == "end" || name == "cend"))
        {
          auto self = eval_container(of);
          if (!self)
            return {};
          const Ids through = self->value.outer;
          const Place place = *self->place;
          borrow(*self, false, loc, true);
          return make_position(place, through, first ? Position::Some : Position::End, e->getType(), loc);
        }
        if (m && m->getNumArgs() == 1 && !is_position(m->getArg(0)->getType()) &&
            (name == "find" || name == "lower_bound" || name == "upper_bound") &&
            is_table(record_of(object_of(m)->IgnoreParenImpCasts()->getType())))
        {
          std::optional<Result> self;
          unordered(2, e, [&](size_t i) {
            if (i == 0)
              self = eval_container(object_of(m));
            else if (Result key = eval(m->getArg(0)); key.glvalue)
              alive(borrow(key, false, m->getArg(0)->getExprLoc()), loc);
            else
              load(key, m->getArg(0)->getExprLoc());
          });
          if (!self || !m_state.reachable)
            return {};
          const Ids through = self->value.outer;
          const Place place = *self->place;
          borrow(*self, false, loc, true);
          return make_position(place, through, Position::Some, e->getType(), loc);
        }
        if (m && name == "erase")
          return eval_erase(m, nullptr);
        if (m && name == "insert" && !is_table(record_of(object_of(m)->IgnoreParenImpCasts()->getType())))
          return eval_insert(m);
        // A multimap says where it put something, and nobody asked.
        if (m && alone && (name == "insert" || name == "emplace") &&
            is_table(record_of(object_of(m)->IgnoreParenImpCasts()->getType())))
        {
          const std::vector<const Expr *> args(m->arg_begin(), m->arg_end());
          eval_std(f, object_of(m), object_of(m)->getType()->isPointerType(), args, e);
          return {};
        }
        if (auto v = eval_algorithm(c, alone))
          return std::move(*v);
      }
      refuse_iterator(e, "where this iterator comes from cannot be checked");
      return {};
    }

    // Everything that uses iterators and gives something else.
    auto Checker::uses_position(const Expr *e) -> std::optional<Result>
    {
      const auto *c = dyn_cast<CallExpr>(e);
      if (!c || !c->getDirectCallee() || !in_std(c->getDirectCallee()) || c->getNumArgs() == 0)
        return std::nullopt;
      const auto loc = e->getExprLoc();
      Result out;
      const auto *o = dyn_cast<CXXOperatorCallExpr>(c);
      if (const auto a = algorithm_in(c); a && a->whole && is_part(a->whole) && eval_over_view(c))
        return out;
      if (algorithm_in(c))
        return eval_algorithm(c, m_alone == e) ? std::optional(out) : std::nullopt;
      if (eval_over_view(c))
        return out;
      if (!o || !is_position(c->getArg(0)->getType()))
        return std::nullopt;

      if (o->getNumArgs() == 2 && is_position(o->getArg(1)->getType()))
      {
        std::vector<Value> sides;
        unordered(2, e, [&](size_t i) { sides.push_back(eval_position(o->getArg(i), false)); });
        if (!m_state.reachable)
          return out;
        for (const Value &v : sides)
          alive(v, loc);
        const auto a = container_of(sides[0]);
        const auto b = container_of(sides[1]);
        if (!a || !b || *a < *b || *b < *a)
        {
          refuse_iterator(e, "it is not clear that both iterators belong to one container");
          return out;
        }
        m_end_test.reset();
        if (o->getOperator() == OO_EqualEqual || o->getOperator() == OO_ExclaimEqual)
          for (const size_t i : {0, 1})
            if (const Root *it = iterator_named(o->getArg(i)); it && is_end(sides[1 - i]))
              m_end_test = {e, {Place{it, false, {}}, o->getOperator() == OO_ExclaimEqual}};
        return out;
      }

      const Root *it = iterator_named(o->getArg(0));
      const bool arrow = o->getOperator() == OO_Arrow;
      if (!it || (!arrow && o->getOperator() != OO_Star))
      {
        out.glvalue = true;
        refuse_iterator(e,
                        it ? "nothing checks that there is such an element. Use an index into the container"
                           : "this may be end(), which has no element. Give the iterator a name, and compare it with "
                             "end() first");
        return out;
      }
      const Value now = eval_position(o->getArg(0), false);
      need_element(e, it, now.full);
      const auto place = container_of(now);
      out.glvalue = true;
      if (!place)
      {
        refuse_iterator(e, "it is not clear which container this iterator belongs to");
        return out;
      }
      const QualType type = arrow ? e->getType()->getPointeeType() : e->getType();
      Result self;
      self.place = place;
      self.glvalue = true;
      if (place->deref)
        self.value.outer = m_state.values[place->root].outer;
      out.value.outer = borrow(self, false, loc, true);
      out.upgrade = place;
      out.upgrade_loan = static_cast<int>(m_loans.size()) - 1;
      out.read_only = type.isConstQualified();
      const Ids inside = all_of(contents(place->root));
      for (const auto &slot : slots_of(type))
        out.value.slots[slot] = inside;
      return out;
    }

    // A value of the enum that a switch without a default does not name.
    auto Checker::find_missing_cases(const SwitchStmt *s) -> void
    {
      const auto *type = s->getCond()->IgnoreParenImpCasts()->getType()->getAsCanonical<EnumType>();
      const EnumDecl *e = type ? type->getDecl()->getDefinition() : nullptr;
      if (!e)
        return;
      std::vector<std::pair<llvm::APSInt, llvm::APSInt>> named; // From and to. Clang allows `case 1 ... 5`.
      for (const SwitchCase *c = s->getSwitchCaseList(); c; c = c->getNextSwitchCase())
        if (const auto *k = dyn_cast<CaseStmt>(c))
        {
          const auto from = k->getLHS()->EvaluateKnownConstInt(m_ctx);
          named.emplace_back(from, k->getRHS() ? k->getRHS()->EvaluateKnownConstInt(m_ctx) : from);
        }
      std::vector<std::string> missing;
      for (const EnumConstantDecl *v : e->enumerators())
        if (llvm::none_of(named, [&](const auto &n) {
              return llvm::APSInt::compareValues(n.first, v->getInitVal()) <= 0 &&
                     llvm::APSInt::compareValues(v->getInitVal(), n.second) <= 0;
            }))
          missing.push_back(v->getNameAsString());
      if (missing.empty())
        return;
      std::string names;
      for (size_t i = 0; i < missing.size() && i < 3; ++i)
        names += (i == 0 ? "'" : ", '") + missing[i] + "'";
      if (missing.size() > 3)
        names += " and " + std::to_string(missing.size() - 3) + " more";
      m_unit.error(s->getSwitchLoc(), "missing-case",
                   "this switch does nothing for " + names + ". Add a case for each, with break if that is right");
    }

    auto Checker::visit_switch(const SwitchStmt *s) -> void
    {
      open_scope();
      if (s->getInit())
        visit(s->getInit());
      if (s->getConditionVariable())
        declare(s->getConditionVariable());
      full(s->getCond());
      const State entry = m_state;
      Breaks breaks{{}, m_scopes.size(), false, {}, 0};
      m_breaks.push_back(&breaks);

      const auto *body = dyn_cast<CompoundStmt>(s->getBody());
      if (!body)
        unsupported(s, "a switch without braces");
      m_state.reachable = false;
      bool has_default = false;
      open_scope();
      if (body)
        for (const Stmt *c : body->body())
        {
          while (const auto *label = dyn_cast<SwitchCase>(c))
          {
            if (isa<DefaultStmt>(label))
            {
              has_default = true;
              const auto *e = s->getCond()->IgnoreParenImpCasts()->getType()->getAsCanonical<EnumType>();
              if (e && m_unit.profile_of(e->getDecl()) != Profile::System)
                m_unit.error(label->getBeginLoc(), "switch-default",
                             "a switch over this project's own enum must list every value instead of using default, "
                             "so that a new value is noticed");
            }
            merge(entry);
            c = label->getSubStmt();
          }
          if (has_case(c))
            unsupported(c, "a case inside another statement");
          visit(c);
        }
      close_scope(s->getEndLoc());
      m_breaks.pop_back();
      for (State &b : breaks.states)
        merge(std::move(b));
      if (!has_default)
      {
        find_missing_cases(s);
        merge(entry);
      }
      close_scope(s->getEndLoc());
    }

    auto Checker::visit(const Stmt *s) -> void
    {
      if (!m_state.reachable || !s)
        return;
      if (const auto *a = dyn_cast<AttributedStmt>(s))
      {
        for (const Attr *x : a->getAttrs())
          if (isa<CXXAssumeAttr>(x))
            m_unit.error(x->getLocation(), "banned", "nothing checks that this assumption is true");
        if (const auto reason = reason_in(a->getAttrs(), m_ctx.getSourceManager()))
        {
          visit_trusted(a->getSubStmt(), a->getAttrs().front()->getLocation(), *reason);
          if (never_returns(a->getSubStmt()))
            m_state.reachable = false;
        }
        else
          visit(a->getSubStmt());
        return;
      }
      if (const auto *c = dyn_cast<CompoundStmt>(s))
        return visit_compound(c, false);
      if (isa<NullStmt>(s))
        return;
      if (spec_kind(s) == Spec::Assert)
        return visit_spec(s);
      if (const auto *d = dyn_cast<DeclStmt>(s))
      {
        for (const Decl *x : d->decls())
          if (const auto *v = dyn_cast<VarDecl>(x))
            declare(v);
          else if (isa<RecordDecl>(x) && !m_lambda)
            continue; // Checked like any other class.
          else if (!isa<TypedefNameDecl, EnumDecl, StaticAssertDecl, UsingDecl, UsingDirectiveDecl, UsingShadowDecl,
                        UsingEnumDecl, EmptyDecl>(x))
            m_unit.error(x->getLocation(), "unsupported", "this declaration is not supported inside a function yet");
        return;
      }
      if (const auto *r = dyn_cast<ReturnStmt>(s))
        return leave(r->getRetValue(), r->getReturnLoc());
      if (const auto *i = dyn_cast<IfStmt>(s))
      {
        if (i->isConsteval())
          return unsupported(s, "if consteval");
        open_scope();
        if (i->getInit())
          visit(i->getInit());
        if (i->getConditionVariable())
          declare(i->getConditionVariable());
        if (i->isConstexpr())
        {
          if (const auto taken = i->getNondiscardedCase(m_ctx); taken)
            visit(*taken);
        }
        else
        {
          Split way = decide(i->getCond());
          m_state = std::move(way.yes);
          State other = std::move(way.no);
          visit(i->getThen());
          std::swap(m_state, other);
          visit(i->getElse());
          // With a constant condition, as in a macro for `assert(false)`, only one side ever goes on.
          bool always = false;
          if (i->getCond()->EvaluateAsBooleanCondition(always, m_ctx))
            (always ? m_state : other).reachable = false;
          merge(std::move(other));
        }
        close_scope(s->getEndLoc());
        return;
      }
      if (const auto *w = dyn_cast<SwitchStmt>(s))
        return visit_switch(w);
      if (isa<BreakStmt>(s) && !m_breaks.empty())
      {
        // Everything declared inside the loop or switch goes out of scope here.
        leave_scopes(m_breaks.back()->scopes, s->getBeginLoc());
        m_breaks.back()->states.push_back(m_state);
        m_state.reachable = false;
        return;
      }
      if (isa<ContinueStmt>(s))
        for (auto it = m_breaks.rbegin(); it != m_breaks.rend(); ++it)
          if ((*it)->loop)
          {
            leave_scopes((*it)->body_scopes, s->getBeginLoc());
            (*it)->continues.push_back(m_state);
            m_state.reachable = false;
            return;
          }
      if (const auto *w = dyn_cast<WhileStmt>(s))
        return visit_loop({s,
                           [&] {
                             if (w->getConditionVariable())
                               declare(w->getConditionVariable());
                             return test(w->getCond());
                           },
                           w->getBody()});
      if (const auto *d = dyn_cast<DoStmt>(s))
        return visit_loop({s, [&] { return test(d->getCond()); }, d->getBody(), nullptr, true});
      if (const auto *f = dyn_cast<ForStmt>(s))
      {
        open_scope();
        if (f->getInit())
          visit(f->getInit());
        if (m_state.reachable)
          visit_loop({s,
                      [&] {
                        if (f->getConditionVariable())
                          declare(f->getConditionVariable());
                        return test(f->getCond());
                      },
                      f->getBody(), f->getInc()});
        close_scope(s->getEndLoc());
        return;
      }
      if (const auto *f = dyn_cast<CXXForRangeStmt>(s))
        return visit_range_for(f);
      if (const auto *e = dyn_cast<Expr>(s))
      {
        check_ignored(e);
        const auto from = m_temporaries.size();
        // A discarded glvalue is not read, but its borrows are still used.
        m_iterator = Iterator::Alone;
        m_alone = e->IgnoreParens();
        for (;;)
        {
          if (const auto *c = dyn_cast<ExprWithCleanups>(m_alone))
            m_alone = c->getSubExpr()->IgnoreParens();
          else if (const auto *c = dyn_cast<CastExpr>(m_alone); c && c->getCastKind() == CK_ToVoid)
            m_alone = c->getSubExpr()->IgnoreParens();
          else
            break;
        }
        Result r = eval(e);
        if (r.glvalue)
          alive(r.value.outer, e->getExprLoc());
        end_temporaries(from, e->getEndLoc());
        if (never_returns(e))
          m_state.reachable = false;
        return;
      }
      if (const auto *t = dyn_cast<CXXTryStmt>(s))
      {
        m_unit.error(t->getBeginLoc(), "exception", "Strict code may not catch exceptions");
        State before = m_state;
        visit(t->getTryBlock());
        // The handlers have to go, so what is inside does not matter, but the code after them may still be reached.
        for (unsigned i = 0; i < t->getNumHandlers(); ++i)
          if (const auto *body = cast<CompoundStmt>(t->getHandler(i)->getHandlerBlock());
              !never_returns(body) && (body->body_empty() || !isa<ReturnStmt>(body->body_back())))
          {
            merge(std::move(before));
            break;
          }
        return;
      }
      unsupported(s, std::string("this statement (") + s->getStmtClassName() + ")");
      if (const auto *t = dyn_cast<SEHTryStmt>(s))
      {
        // It is refused anyway. Saying that a value is missing after it would only be confusing.
        const auto returns = [](const CompoundStmt *b) {
          return b && !b->body_empty() && isa<ReturnStmt>(b->body_back());
        };
        const SEHExceptStmt *handler = t->getExceptHandler();
        if (returns(t->getTryBlock()) && (!handler || returns(handler->getBlock())))
          m_state.reachable = false;
      }
    }

    auto Checker::declare_params() -> bool
    {
      for (unsigned i = 0; i < m_f->getNumParams(); ++i)
      {
        const ParmVarDecl *p = m_f->getParamDecl(i);
        const QualType t = p->getType();
        // The caller's list outlives the call, and nothing can keep it: no other place may have this type.
        const bool list = std_name(record_of(t)) == "initializer_list";
        if (list && !t->isReferenceType())
        {
          if (!check_type(elements_of(record_of(t))[0], p->getLocation(), false))
            return false;
        }
        else if (!check_type(t, p->getLocation()))
          return false;
        auto root = std::make_unique<Root>(Root{p->getNameAsString(), t.getNonReferenceType(), t->isReferenceType(),
                                                !t->isLValueReferenceType(), p->getLocation()});
        Value &v = m_state.values[root.get()];
        if (root->is_ref)
          v.outer = region_ids({m_sig.params[i].outer});
        for (const auto &[s, names] : m_sig.params[i].slots)
        {
          v.slots[s] = region_ids(names);
          note_lambdas(root->type, v.slots[s]);
          if (is_mutable_span(t))
            mark_mutable(v.slots[s]);
        }
        m_vars[p] = root.get();
        m_scopes.back().push_back(root.get());
        m_roots.push_back(std::move(root));
      }
      return true;
    }

    // Finds uses of `this`, and whether each only names a field.
    struct ThisUses : RecursiveASTVisitor<ThisUses>
    {
      std::function<void(const Expr *, const FieldDecl *)> see;

      auto shouldVisitImplicitCode() const -> bool
      {
        return true;
      }

      auto TraverseMemberExpr(MemberExpr *e, DataRecursionQueue * = nullptr) -> bool
      {
        const Expr *base = e->getBase()->IgnoreParenImpCasts();
        if (const auto *f = dyn_cast<FieldDecl>(e->getMemberDecl()); f && isa<CXXThisExpr>(base))
        {
          see(e, f);
          return true;
        }
        return TraverseStmt(e->getBase());
      }

      auto VisitCXXThisExpr(CXXThisExpr *e) -> bool
      {
        see(e, nullptr);
        return true;
      }
    };

    // Until a constructor's body starts, only the members that already have a value can be used.
    auto Checker::check_before_ready(const Expr *e, const std::set<const FieldDecl *> &ready) -> void
    {
      ThisUses uses;
      uses.see = [&](const Expr *at, const FieldDecl *f) {
        if (f && ready.count(f->getCanonicalDecl()))
          return;
        const auto *own = cast<CXXMethodDecl>(m_f)->getParent();
        if (f && !ready.empty() && cast<CXXRecordDecl>(f->getParent())->getCanonicalDecl() != own->getCanonicalDecl())
          return; // Base classes come first.
        m_unit.error(at->getExprLoc(), "uninitialized",
                     f ? "'" + f->getNameAsString() + "' is used before it has a value"
                       : std::string("the object is used before all its members have a value"));
      };
      if (!isa<CXXDefaultInitExpr>(e))
        uses.TraverseStmt(const_cast<Expr *>(e));
    }

    // While an abstract class is being made or destroyed, a virtual call would find no function.
    auto Checker::check_abstract_this(const Stmt *s) -> void
    {
      ThisUses uses;
      uses.see = [&](const Expr *at, const FieldDecl *f) {
        if (!f)
          m_unit.error(at->getExprLoc(), "unsupported",
                       "a constructor or destructor of a class with pure virtual functions can only use its fields, "
                       "because a virtual call would find no function");
      };
      uses.TraverseStmt(const_cast<Stmt *>(s));
    }

    // Nothing uses the value of `e`. That must not be something that somebody has to look at, such as an error.
    // Moves what stays to the front, and says where that ends. libstdc++ does not mark these, unlike libc++.
    auto only_says_the_end(const FunctionDecl *f) -> bool
    {
      if (!f || !in_std(f))
        return false;
      StringRef name = f->getIdentifier() ? f->getName() : StringRef();
      if (const auto *m = dyn_cast<CXXMethodDecl>(f))
      {
        if (m->getOverloadedOperator() != OO_Call) // Such as list::remove, which does it all.
          return false;
        name = m->getParent()->getIdentifier() ? m->getParent()->getName() : StringRef(); // std::ranges::__remove_fn
        name.consume_front("__");
        name.consume_back("_fn");
      }
      return name == "remove" || name == "remove_if" || name == "unique";
    }

    auto Checker::check_ignored(const Expr *e) -> void
    {
      e = e->IgnoreImplicit()->IgnoreParens()->IgnoreImplicit();
      if (const auto *c = dyn_cast<ConditionalOperator>(e))
      {
        check_ignored(c->getTrueExpr());
        check_ignored(c->getFalseExpr());
      }
      if (const auto *b = dyn_cast<BinaryOperator>(e); b && b->getOpcode() == BO_Comma)
      {
        check_ignored(b->getLHS());
        check_ignored(b->getRHS());
      }
      if (const auto *c = dyn_cast<CXXFunctionalCastExpr>(e))
        e = c->getSubExpr()->IgnoreImplicit(); // T(x)
      std::string why;
      if (const auto *c = dyn_cast<CallExpr>(e))
      {
        const auto *mark = c->getUnusedResultAttr(m_ctx).second;
        if (!mark && !only_says_the_end(c->getDirectCallee()))
          return;
        why = mark ? mark->getMessage().str() : "what is behind it still has to be erased";
      }
      else if (const auto *c = dyn_cast<CXXConstructExpr>(e);
               c && (c->getConstructor()->hasAttr<WarnUnusedResultAttr>() ||
                     c->getConstructor()->getParent()->hasAttr<WarnUnusedResultAttr>()))
        ;
      else
        return;
      m_unit.error(e->getExprLoc(), "ignored-result",
                   "nobody looks at this result, and it is [[nodiscard]]" + (why.empty() ? "" : ": " + why));
    }

    auto Checker::run() -> void
    {
      const auto loc = m_f->getLocation();
      const FunctionDecl *first = pattern_of(m_f);
      m_sig = signature_of(first, m_f);
      if (!m_sig.problem.empty())
      {
        m_unit.error(loc, "missing-lifetime", "this function was not borrow checked: " + m_sig.problem, {},
                     offer_for(m_unit, first, m_f, m_sig));
        return;
      }
      const FunctionDecl *here = m_f->getTemplateInstantiationPattern() ? nullptr : m_f;
      if (here && here != first && signature_of(here, m_f).text() != m_sig.text())
        m_unit.error(loc, "annotation-mismatch", "the lifetimes here differ from the first declaration",
                     {m_unit.note(first->getLocation(), "it is declared here")});

      m_kept = new_root("what a lambda keeps", m_ctx.VoidPtrTy, false, loc);
      const auto *method = dyn_cast<CXXMethodDecl>(m_f);
      if (m_f->isVariadic())
      {
        m_unit.error(loc, "unsupported", "variadic functions are not supported yet");
        return;
      }
      if (m_f->getReturnType()->isRValueReferenceType())
      {
        m_unit.error(loc, "unsupported", "returning an rvalue reference is not supported");
        return;
      }
      if (!m_f->getReturnType()->isVoidType() && !check_type(m_f->getReturnType(), loc))
        return;

      // A mutable result must come from something the caller lent mutably.
      std::set<std::string> from_names;
      if (mutable_target(m_f->getReturnType()))
        from_names.insert(m_sig.result.outer);
      if (is_mutable_span(m_f->getReturnType()))
        for (const auto &[_, names] : m_sig.result.slots)
          from_names.insert(names.begin(), names.end());
      for (const std::string &from : from_names)
      {
        bool ok = from != "self" || (method && !method->isConst());
        for (unsigned i = 0; i < m_sig.params.size(); ++i)
        {
          const QualType t = m_f->getParamDecl(i)->getType();
          if (m_sig.params[i].outer == from && !mutable_target(t))
            ok = false;
          if (!is_mutable_span(t))
            for (const auto &[_, names] : m_sig.params[i].slots)
              ok = ok && !names.count(from);
        }
        if (!ok || from == "static" || m_sig.self.slots.count(from))
          m_unit.error(loc, "mutable-from-shared", "the result can change something that was only lent for reading");
      }

      open_scope();
      if (method && !method->isStatic())
      {
        auto root = std::make_unique<Root>(Root{"*this", method->getFunctionObjectParameterType(), true, false, loc});
        m_this = root.get();
        m_roots.push_back(std::move(root));
        // While a constructor or destructor runs, the object cannot be reached by anyone else either.
        m_state.values[m_this].outer = {region("self")};
        for (const auto &[s, names] : m_sig.self.slots)
          m_state.values[m_this].slots[s] = isa<CXXConstructorDecl>(m_f) ? Ids{} : region_ids(names);
        m_making = isa<CXXConstructorDecl>(m_f);
        m_unsettled = m_f->isUserProvided() && holds_promise(m_this->type) &&
                      (isa<CXXDestructorDecl>(m_f) || m_f->getOverloadedOperator() == OO_Equal);
        if (!isa<CXXConstructorDecl>(m_f))
          note_lambdas(m_this->type, all_of(m_state.values[m_this].slots));
      }
      if (!declare_params())
        return;

      const bool making = isa<CXXConstructorDecl>(m_f);
      if ((making || isa<CXXDestructorDecl>(m_f)) && method->getParent()->isAbstract())
      {
        if (making)
          for (const CXXCtorInitializer *init : cast<CXXConstructorDecl>(m_f)->inits())
            check_abstract_this(init->getInit());
        check_abstract_this(m_f->getBody());
      }
      std::set<const FieldDecl *> ready;
      if (const auto *ctor = dyn_cast<CXXConstructorDecl>(m_f))
        for (const CXXCtorInitializer *init : ctor->inits())
        {
          const Expr *e = init->getInit();
          check_before_ready(e, ready);
          if (init->isMemberInitializer())
            ready.insert(init->getMember()->getCanonicalDecl());
          if (!init->isMemberInitializer())
          {
            const auto from = m_temporaries.size();
            const Value v = rvalue(e);
            if (init->isDelegatingInitializer())
              for (const auto &[slot, ids] : v.slots)
                add(m_state.values[m_this].slots[slot], ids);
            else if (!all_of(v.slots).empty())
            {
              for (const CXXBaseSpecifier &b : ctor->getParent()->bases())
              {
                if (!same_type(b.getType(), QualType(init->getBaseClass(), 0)))
                  continue;
                for (const auto &[slot, names] : shape_of_base(ctor->getParent(), b))
                {
                  const auto it = v.slots.find(slot);
                  const Ids ids = it == v.slots.end() ? all_of(v.slots) : it->second;
                  for (const auto &n : names)
                    if (n == "static")
                      only_static(ids, "this base class", e->getExprLoc());
                    else
                      add(m_state.values[m_this].slots[n], ids);
                }
              }
            }
            end_temporaries(from, e->getEndLoc());
            continue;
          }
          if (const auto *d = dyn_cast<CXXDefaultInitExpr>(e))
          {
            if (makes_full(d->getExpr()))
              m_state.full.insert(Place{m_this, true, {init->getMember()}});
            continue;
          }
          const FieldDecl *field = init->getMember();
          const auto from = m_temporaries.size();
          const Shape shape =
              shape_of(pattern_of(field)->getType(), field->getType(), [](const char *) { return std::string(); });
          const auto put = [&](const std::string &name, const Ids &ids) {
            if (name != "static" && !m_state.values[m_this].slots.count(name))
              return; // Reported with the class.
            if (name == "static")
              only_static(ids, "this field", e->getExprLoc());
            else
              add(m_state.values[m_this].slots[name], ids);
          };
          Result r = take_span(e);
          const bool full = may_be_empty(field->getType()) && known_full(r);
          if (field->getType()->isReferenceType())
          {
            const Ids ids = borrow(r, mutable_target(field->getType()), e->getExprLoc());
            if (is_mutable_member(field))
              mark_mutable(ids);
            put(shape.outer, ids);
          }
          else
            r.value = load(r, e->getExprLoc());
          for (const auto &[s, ids] : fit(r.value.slots, e->getType(), field->getType()))
            for (const auto &n : shape.slots.at(s))
              put(n, ids);
          end_temporaries(from, e->getEndLoc());
          if (Result self = this_object(); full && self.place)
          {
            self.place->path.push_back(field);
            m_state.full.insert(*self.place);
          }
        }

      if (const auto *ctor = dyn_cast<CXXConstructorDecl>(m_f); ctor && !ctor->isDelegatingConstructor())
        for (const FieldDecl *f : ctor->getParent()->fields())
          if (!f->isUnnamedBitField() && !ready.count(f->getCanonicalDecl()) && leaves_unset(f->getType()))
            m_unit.error(loc, "uninitialized",
                         "this constructor leaves '" + f->getNameAsString() +
                             "' without a value. Give it one before the body",
                         {m_unit.note(f->getLocation(), "it is declared here")});

      if (const auto *ctor = dyn_cast<CXXConstructorDecl>(m_f); ctor && !ctor->isDelegatingConstructor())
        for (const FieldDecl *f : promises_of(ctor->getParent()))
          if (!m_state.full.count(Place{m_this, true, {f}}))
            m_unit.error(loc, "maybe-empty",
                         "an AU_INVARIANT says that '" + f->getNameAsString() +
                             "' is never empty, and this constructor may leave it so. Give it a value before the body");
      m_making = false;

      const auto *body = dyn_cast<CompoundStmt>(m_f->getBody());
      if (!body)
      {
        m_unit.error(loc, "unsupported", "function try blocks are not allowed");
        return;
      }
      find_blocks(body, m_blocks, m_bad_blocks);
      visit_compound(body, true);
      if (m_state.reachable)
        leave(nullptr, body->getRBracLoc());
      check_skipped();
    }

    // ---- Finding what to check --------------------------------------------------------------------

    // Every lambda outside system headers, by its type. One can be called far from where it is written.
    class LambdaFinder : public RecursiveASTVisitor<LambdaFinder>
    {
  public:
      LambdaFinder(Unit &unit, Lambdas &lambdas) : m_unit(unit), m_lambdas(lambdas)
      {
      }

      auto shouldVisitTemplateInstantiations() const -> bool
      {
        return true;
      }

      auto TraverseDecl(Decl *d) -> bool
      {
        if (d && !isa<TranslationUnitDecl>(d) && m_unit.profile_of(d) == Profile::System)
          return true;
        return RecursiveASTVisitor::TraverseDecl(d);
      }

      auto VisitLambdaExpr(LambdaExpr *e) -> bool
      {
        m_lambdas.written[e->getLambdaClass()->getCanonicalDecl()] = e;
        return true;
      }

  private:
      Unit &m_unit;
      Lambdas &m_lambdas;
    };

    class Finder : public RecursiveASTVisitor<Finder>
    {
  public:
      explicit Finder(Unit &unit, Lambdas &lambdas) : m_unit(unit), m_lambdas(lambdas)
      {
      }

      std::vector<const FunctionDecl *> functions;
      std::vector<const CXXRecordDecl *> classes;
      std::vector<const VarDecl *> constants;

      auto shouldVisitTemplateInstantiations() const -> bool
      {
        return true;
      }

      auto TraverseDecl(Decl *d) -> bool
      {
        if (d && !isa<TranslationUnitDecl>(d) && m_unit.origin_of(d->getLocation()) != Origin::Project)
          return true;
        return RecursiveASTVisitor::TraverseDecl(d);
      }

      auto TraverseLambdaExpr(LambdaExpr *) -> bool
      {
        return true; // Reported where it is used, except in specifications.
      }

      // Remembers trusted code for the report, and asks for a reason.
      auto note_trusted(const NamedDecl *d, const std::string &reason) -> void
      {
        if (reason.empty())
          m_unit.error(d->getLocation(), "trusted-reason",
                       "trusted code must say why: AU_TRUSTED(\"reason\"), or a SAFETY: comment right above AU_UNSAFE");
        m_unit.results.trusted.push_back({m_unit.position(d->getLocation()), d->getQualifiedNameAsString(), reason});
      }

      // The definition is compared with the first declaration when it is checked. This is for all others.
      auto compare_declared(const FunctionDecl *f) -> void
      {
        const FunctionDecl *first = f->getCanonicalDecl();
        if (f != first && !f->isImplicit() && !f->isDependentContext() && !f->isTemplateInstantiation() &&
            m_unit.profile_of(f) == Profile::Strict && signature_of(f, f).text() != signature_of(first, f).text())
          m_unit.error(f->getLocation(), "annotation-mismatch", "the lifetimes here differ from the first declaration",
                       {m_unit.note(first->getLocation(), "it is declared here")});
      }

      auto VisitFunctionDecl(FunctionDecl *f) -> bool
      {
        if (!f->doesThisDeclarationHaveABody())
          compare_declared(f);
        if (f->isImplicit() || !f->doesThisDeclarationHaveABody() || is_macro_helper(f))
          return true;
        const Profile p = m_unit.profile_of(f);
        if (p == Profile::System)
          return true;
        const Profile declared = m_unit.profile_of(f->getCanonicalDecl());
        if (declared == Profile::Strict && p != Profile::Strict && p != Profile::Trusted && !trusted_reason(f))
          m_unit.error(f->getLocation(), "profile",
                       "this is declared in a Strict file, so it must be defined in a Strict or Trusted one");
        if (const auto *m = dyn_cast<CXXMethodDecl>(f);
            m && p != Profile::Strict && p != Profile::Trusted && !trusted_reason(f) && !f->isDependentContext())
          for (const CXXMethodDecl *base : m->overridden_methods())
            if (const Profile b = m_unit.profile_of(base); b == Profile::Strict || b == Profile::Trusted)
              m_unit.error(f->getLocation(), "profile",
                           "this overrides a function that Strict code may call, so it must be Strict or Trusted too");
        if (f->isDependentContext())
        {
          if (p == Profile::Strict && !used(f) && !is_invariant(f))
            m_unit.warning(f->getLocation(), "not-instantiated",
                           "'" + f->getQualifiedNameAsString() +
                               "' was not checked: no file that was read uses this template");
          if (!used(f) && f->isExternallyVisible() && f->getAccess() != AS_private)
            check_marks(m_unit, f);
          return true;
        }
        if (f->isTemplateInstantiation())
        {
          const auto &sm = m_unit.ctx.getSourceManager();
          if (const PresumedLoc at = sm.getPresumedLoc(sm.getExpansionLoc(f->getLocation())); at.isValid())
            m_unit.results.used_templates.emplace(at.getFilename(), at.getLine(), at.getColumn());
        }
        check_promise(m_unit, f);
        if (const auto *m = dyn_cast<CXXMethodDecl>(f))
        {
          check_override(m_unit, m);
          // Trusted code too: nobody who calls the base sees what is written here.
          for (const CXXMethodDecl *base : m->overridden_methods())
            if (((p == Profile::Strict && !trusted_reason(f)) ||
                 ((p == Profile::Trusted || trusted_reason(f)) && m_unit.profile_of(base) != Profile::System)) &&
                signature_of(pattern_of(base), base).text() != signature_of(pattern_of(f), f).text())
              m_unit.error(f->getLocation(), "annotation-mismatch",
                           "the lifetimes here differ from the function this overrides, which is what callers see",
                           {m_unit.note(base->getLocation(), "it is declared here")});
        }
        // Others only matter if Strict code calls them, and are looked at then.
        if (f->isExternallyVisible() && f->getAccess() != AS_private)
          check_marks(m_unit, f);
        if (const auto reason = trusted_reason(f))
        {
          if (reason->empty())
            m_unit.error(
                f->getLocation(), "trusted-reason",
                "trusted code must say why: AU_TRUSTED(\"reason\"), or a SAFETY: comment right above AU_UNSAFE");
          m_unit.results.trusted.push_back({m_unit.position(f->getLocation()), f->getQualifiedNameAsString(), *reason});
          return true;
        }
        if (const auto op = f->getOverloadedOperator();
            p == Profile::Strict && !isa<CXXMethodDecl>(f) &&
            (op == OO_New || op == OO_Array_New || op == OO_Delete || op == OO_Array_Delete))
          m_unit.error(f->getLocation(), "unsupported",
                       "the whole program would use this operator new or delete, so it must be trusted");
        if (p == Profile::Strict && !f->isDefaulted())
          functions.push_back(f);
        else if (is_proven(f))
          m_unit.error(f->getLocation(), "spec", "AU_PROVEN needs a Strict file");
        return true;
      }

      // Globals and static locals are initialized outside any function check, so only constants are allowed.
      auto VisitVarDecl(VarDecl *v) -> bool
      {
        if (const auto reason = v->hasGlobalStorage() ? trusted_reason(v) : std::nullopt;
            reason && v->isFirstDecl() && m_unit.profile_of(v) == Profile::Strict)
          note_trusted(v, *reason);
        if (m_unit.is_checked(v->getLocation()) && !trusted_reason(v) &&
            !(v->getDeclContext()->isFunctionOrMethod() && trusted_reason(cast<Decl>(v->getDeclContext()))))
          check_shared_global(m_unit, v);
        const Expr *init = v->hasGlobalStorage() && !v->getType()->isDependentType() ? v->getInit() : nullptr;
        if (!init || init->isValueDependent() || m_unit.profile_of(v) != Profile::Strict || trusted_reason(v) ||
            (v->getDeclContext()->isFunctionOrMethod() && trusted_reason(cast<Decl>(v->getDeclContext()))))
          return true;
        constants.push_back(v); // Checked when every lambda is known.
        if (!v->hasConstantInitialization())
          m_unit.error(v->getLocation(), "unsupported",
                       "a global can only be initialized with a constant in Strict. '" + v->getNameAsString() +
                           "' is not");
        return true;
      }

      auto VisitCXXRecordDecl(CXXRecordDecl *r) -> bool
      {
        if (!r->isImplicit())
          check_thread_marks(m_unit, r);
        if (const auto reason = trusted_reason(r); reason && r->isThisDeclarationADefinition() && pattern_of(r) == r &&
                                                   m_unit.profile_of(r) == Profile::Strict)
          note_trusted(r, *reason);
        if (r->isThisDeclarationADefinition() && !r->isImplicit() && !r->isLambda() &&
            m_unit.profile_of(r) == Profile::Trusted && !trusted_reason(r) && lifetimes_of(r).empty())
          for (const FieldDecl *f : r->fields())
            if (const QualType t = f->getType();
                t->isReferenceType() || (t->isPointerType() && !t->isFunctionPointerType()) || is_view(record_of(t)))
            {
              m_unit.warning(f->getLocation(), "hidden-borrow",
                             "'" + r->getNameAsString() +
                                 "' holds this without AU_LIFETIME, so Strict code will not know "
                                 "that it borrows. If it owns it, mark the class AU_TRUSTED with that reason");
              break;
            }
        if (!r->isThisDeclarationADefinition() || r->isLambda() || r->isImplicit() ||
            m_unit.profile_of(r) != Profile::Strict || trusted_reason(r) || r->isDependentContext())
          return true;
        classes.push_back(r); // Checked when every lambda is known.
        return true;
      }

  private:
      Unit &m_unit;
      Lambdas &m_lambdas;

      auto used(const FunctionDecl *f) -> bool
      {
        const FunctionDecl *target = f->getCanonicalDecl();
        for (const FunctionDecl *g : instantiated())
          if (pattern_of(g) == target)
            return true;
        return false;
      }

      // Every instantiated function body in the unit.
      auto instantiated() -> const std::vector<const FunctionDecl *> &
      {
        struct Collect : RecursiveASTVisitor<Collect>
        {
          std::vector<const FunctionDecl *> *out;
          Unit *unit;

          auto shouldVisitTemplateInstantiations() const -> bool
          {
            return true;
          }

          auto TraverseDecl(Decl *d) -> bool
          {
            if (d && !isa<TranslationUnitDecl>(d) && unit->profile_of(d) == Profile::System)
              return true;
            return RecursiveASTVisitor::TraverseDecl(d);
          }

          auto VisitFunctionDecl(FunctionDecl *f) -> bool
          {
            if (!f->isDependentContext() && f->doesThisDeclarationHaveABody() && f->isTemplateInstantiation())
              out->push_back(f);
            return true;
          }
        };

        if (!m_collected)
        {
          Collect c;
          c.out = &m_instantiated;
          c.unit = &m_unit;
          c.TraverseDecl(m_unit.ctx.getTranslationUnitDecl());
          m_collected = true;
        }
        return m_instantiated;
      }

      bool m_collected = false;
      std::vector<const FunctionDecl *> m_instantiated;

  public:
      auto check_class(const CXXRecordDecl *r) -> void
      {
        const auto loc = r->getLocation();
        const std::string name = "'" + r->getNameAsString() + "'";
        if (r->isUnion())
          return m_unit.error(loc, "banned", "unions are not allowed in Strict");
        // A template with a type that is not in the model. Whoever names that in Strict gets the report.
        if (const auto *s = dyn_cast<ClassTemplateSpecializationDecl>(r))
          for (const TemplateArgument &arg : s->getTemplateArgs().asArray())
            if (arg.getKind() == TemplateArgument::Type)
              if (const CXXRecordDecl *of = record_of(arg.getAsType());
                  of && m_unit.profile_of(of) == Profile::System && !is_known(of) && !is_foreign_numbers(of))
                return;
        Checker(m_unit, nullptr, m_lambdas).check_field_type(m_unit.ctx.getCanonicalTagType(r), loc);
        const auto slots = slots_of(m_unit.ctx.getCanonicalTagType(r));
        for (const CXXMethodDecl *m : r->methods())
          if (const auto op = m->getOverloadedOperator();
              (op == OO_New || op == OO_Array_New || op == OO_Delete || op == OO_Array_Delete) && !trusted_reason(m))
            m_unit.error(m->getLocation(), "unsupported",
                         "the library would use this class's own operator new or delete, so it must be trusted");
        if (r->hasAttr<PackedAttr>())
          m_unit.error(loc, "banned", "a packed class has members that a reference cannot refer to");
        for (const FieldDecl *f : promises_of(r))
        {
          const Expr *init = f->getInClassInitializer();
          const bool by_itself =
              r->needsImplicitDefaultConstructor() || llvm::any_of(r->ctors(), [](const CXXConstructorDecl *c) {
                return c->isDefaultConstructor() && !c->isUserProvided() && !c->isDeleted();
              });
          if (r->isAggregate())
            m_unit.error(f->getLocation(), "maybe-empty",
                         "an AU_INVARIANT says that '" + f->getNameAsString() +
                             "' is never empty, but anyone can make a " + name + " in which it is. Add a constructor");
          else if (by_itself && !(init && makes_full(init)))
            m_unit.error(
                f->getLocation(), "maybe-empty",
                "an AU_INVARIANT says that '" + f->getNameAsString() +
                    "' is never empty, but the default constructor leaves it so. Give it an initial value from "
                    "make_unique or make_shared");
        }
        std::vector<const FieldDecl *> nameless; // Those that hold a borrow, but do not say so.
        for (const FieldDecl *f : r->fields())
        {
          const QualType t = f->getType();
          if (const auto reason = trusted_reason(f))
          {
            if (reason->empty())
              m_unit.error(
                  f->getLocation(), "trusted-reason",
                  "trusted code must say why: AU_TRUSTED(\"reason\"), or a SAFETY: comment right above AU_UNSAFE");
            m_unit.results.trusted.push_back(
                {m_unit.position(f->getLocation()), f->getQualifiedNameAsString(), *reason});
            // Trusted code looks after it. But without a destructor it is a borrow, and users have to know.
            const Shape shape = shape_of(pattern_of(f)->getType(), t, [](const char *) { return std::string(); });
            const bool forever = shape.outer == "static" || llvm::any_of(shape.slots, [](const auto &slot) {
                                   return slot.second.count("static") != 0;
                                 });
            if (forever || (holds_raw(t) ? !r->hasTrivialDestructor() || !slots.empty() : slots_of(t).empty()))
              continue;
          }
          if (const CXXRecordDecl *in = record_of(t); in && in->isUnion() && trusted_reason(in))
            continue;
          if (f->isMutable() && !trusted_reason(f))
            m_unit.error(
                f->getLocation(), "banned",
                "a mutable field can change behind a shared borrow. Auxid's Cell, Atomic and Mutex can do that safely");
          const auto says_static = [](const FieldDecl *x) {
            const Shape shape =
                shape_of(pattern_of(x)->getType(), x->getType(), [](const char *) { return std::string(); });
            return llvm::any_of(shape.slots, [](const auto &slot) { return slot.second.count("static") != 0; });
          };
          const bool lends =
              is_mutable_member(f) && slots_of(t->getPointeeType()).empty() &&
              shape_of(pattern_of(f)->getType(), t, [](const char *) { return std::string(); }).outer != "static";
          if (holds_raw(t) && !mutable_target(t))
          {
            m_unit.error(
                f->getLocation(), "raw-pointer",
                "nothing says who owns what this member points to. Use a unique_ptr if the object owns it, and "
                "a reference or a span if not");
            continue;
          }
          if ((mutable_target(t) && !lends) || t->isRValueReferenceType() || holds_raw(t) ||
              (is_mutable_span(t) && says_static(f)))
          {
            m_unit.error(
                f->getLocation(), "unsupported",
                "this kind of mutable borrow is not supported yet in a class. Only a span, or a reference to something "
                "that holds no borrows itself, is");
            continue;
          }
          Checker types(m_unit, nullptr, m_lambdas);
          if (!types.check_field_type(t, f->getLocation()))
            continue;
          const Shape shape = shape_of(pattern_of(f)->getType(), t, [](const char *) { return std::string(); });
          std::set<std::string> names;
          if (t->isReferenceType())
            names.insert(shape.outer);
          for (const auto &[_, n] : shape.slots)
            names.insert(n.begin(), n.end());
          for (const auto &n : names)
            if (n.empty())
              nameless.push_back(f);
            else if (n != "static" && std::find(slots.begin(), slots.end(), n) == slots.end())
              m_unit.error(f->getLocation(), "missing-lifetime", name + " has no lifetime '" + n + "'");
          if (const Expr *init = f->getInClassInitializer(); init && !init->isValueDependent())
          {
            bool own = false;
            ThisUses uses;
            uses.see = [&](const Expr *, const FieldDecl *) { own = true; };
            uses.TraverseStmt(const_cast<Expr *>(init));
            if (own)
              m_unit.error(init->getExprLoc(), "unsupported",
                           "the initial value of a field cannot use the object yet. Set it in the constructor");
            else
              Checker(m_unit, nullptr, m_lambdas).run_constant(init, t, true);
          }
        }
        for (const FieldDecl *f : nameless)
          m_unit.error(
              f->getLocation(), "missing-lifetime",
              "this field holds a borrow. Give " + name + " a lifetime with AU_LIFETIME, and the field AU_IN", {},
              nameless.size() == 1 ? offer_for(m_unit, r, f) : std::nullopt); // Several could have more than one.
      }
    };
  } // namespace

  auto check_unit(Unit &unit) -> void
  {
    Lambdas lambdas;
    LambdaFinder all(unit, lambdas);
    all.TraverseDecl(unit.ctx.getTranslationUnitDecl());
    Finder finder(unit, lambdas);
    finder.TraverseDecl(unit.ctx.getTranslationUnitDecl());
    for (const CXXRecordDecl *r : finder.classes)
      finder.check_class(r);
    for (const VarDecl *v : finder.constants)
      // The compiler itself works out a constexpr value, and refuses undefined behavior and unset numbers in it. So
      // here a constructor of another library can be used.
      if (v->isConstexpr() && is_foreign_numbers(record_of(v->getType())))
        unit.foreign_types.insert(record_of(v->getType()));
      else if (v->hasConstantInitialization())
        Checker(unit, nullptr, lambdas).run_constant(v->getInit(), v->getType(), false);
    for (const FunctionDecl *f : finder.functions)
    {
      unit.found.clear();
      unit.function = f->getQualifiedNameAsString();
      const size_t reported = unit.results.diagnostics.size();
      Checker(unit, f, lambdas).run();
      leave_out_follow_ups(unit.results.diagnostics, reported);
      unit.need_endless_loops(f);
      unit.need_stack_probes(f);
      const std::string name = unit.position(f->getLocation()) + " " + f->getQualifiedNameAsString();
      unit.results.checked.insert(name);
      if (!unit.found.empty())
        unit.results.refused[name].merge(unit.found);
      if (is_proven(f))
        unit.results.proven.insert(f->getQualifiedNameAsString());
    }
    unit.function.clear();
    check_depth(unit, finder.functions);
    check_chains(unit, finder.classes);
    check_digits(unit, finder.functions);
    check_ranges(unit, finder.functions);
    check_flags(unit, finder.functions);
    check_copies(unit, finder.functions);
    check_exceptions(unit);
    unit.report_arithmetic();
    if (unit.unhardened.isValid())
      unit.error(unit.unhardened, "unhardened",
                 "Strict relies on the standard library to stop the program at a wrong index or an empty value, and it "
                 "is built without those checks. With libc++, add "
                 "-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST, with libstdc++ -D_GLIBCXX_ASSERTIONS, and with "
                 "Microsoft's library -D_MSVC_STL_HARDENING=1. The program itself needs the same flag");
  }

  auto lifetimes_text(const FunctionDecl *f) -> std::string
  {
    const Signature sig = signature_of(pattern_of(f), f);
    return sig.text() + sig.problem;
  }

  static auto shape_text(QualType written, QualType actual) -> std::string
  {
    const Shape s = shape_of(written, actual, [](const char *) { return std::string("?"); });
    std::string text = s.outer;
    for (const auto &[slot, names] : s.slots)
    {
      text += ";" + slot + "=";
      for (const auto &n : names)
        text += n + ",";
    }
    return text;
  }

  auto lifetimes_text(const VarDecl *v) -> std::string
  {
    return shape_text(v->getType(), v->getType());
  }

  auto lifetimes_text(const CXXRecordDecl *r) -> std::string
  {
    std::string text;
    for (const auto &name : lifetimes_of(r))
      text += name + ",";
    for (const FieldDecl *f : r->fields())
      text += "|" + shape_text(pattern_of(f)->getType(), f->getType());
    return text + thread_marks_text(r);
  }

  auto std_class_name(const CXXRecordDecl *r) -> std::string
  {
    return std_name(r);
  }

  auto type_arguments(const CXXRecordDecl *r) -> std::vector<QualType>
  {
    return type_args(r);
  }

  auto is_known_library(const CXXRecordDecl *r) -> bool
  {
    return is_known(r) && !is_stream(r);
  }

  auto is_only_numbers(const CXXRecordDecl *r) -> bool
  {
    return is_foreign_numbers(r);
  }

  auto find_unmarked(Unit &unit) -> void
  {
    struct Marks : RecursiveASTVisitor<Marks>
    {
      Unit *unit;

      auto skipped(const Decl *d) const -> bool
      {
        const Profile p = unit->profile_of(d);
        return p == Profile::Legacy || p == Profile::Standard;
      }

      auto TraverseDecl(Decl *d) -> bool
      {
        return !d || !is_ours(*unit, d) || RecursiveASTVisitor::TraverseDecl(d);
      }

      auto VisitFunctionDecl(FunctionDecl *f) -> bool
      {
        if (f->isImplicit() || !f->doesThisDeclarationHaveABody() || f->isDependentContext() || !skipped(f))
          return true;
        Source &file = unit->source(f->getLocation()); // Known from here on, also if it needs no marks.
        if (const Signature sig = signature_of(f->getCanonicalDecl(), f); !sig.problem.empty())
          file.unmarked.insert(unit->spot(f->getLocation(), "'" + f->getNameAsString() + "': " + sig.problem));
        return true;
      }

      auto VisitFieldDecl(FieldDecl *f) -> bool
      {
        const auto *r = dyn_cast<CXXRecordDecl>(f->getParent());
        const QualType t = f->getType();
        if (!r || r->isLambda() || r->isDependentContext() || t->isDependentType() || !skipped(f))
          return true;
        const Shape shape = shape_of(t, t, [](const char *) { return std::string(); });
        const bool open = (t->isReferenceType() && shape.outer.empty()) ||
                          llvm::any_of(shape.slots, [](const auto &s) { return s.second.count("") != 0; });
        if (open)
          unit->source(f->getLocation())
              .unmarked.insert(unit->spot(f->getLocation(), "'" + f->getNameAsString() + "' of '" +
                                                                r->getNameAsString() +
                                                                "' holds a borrow. Give the class AU_LIFETIME, and "
                                                                "the field AU_IN"));
        return true;
      }
    };

    Marks marks;
    marks.unit = &unit;
    marks.TraverseDecl(unit.ctx.getTranslationUnitDecl());
  }
} // namespace av
