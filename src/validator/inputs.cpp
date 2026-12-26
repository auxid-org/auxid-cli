// auxid-validator: tries functions with generated inputs, for AU_REQUIRES and AU_ENSURES.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// AU_REQUIRES says which inputs a function accepts, so the validator can make some up and see whether AU_ENSURES holds.
// The functions do not really run, because that could do anything: Clang evaluates them, as it does for constexpr. That
// changes nothing outside, and notices undefined behavior by itself. Nothing in it needs to be constexpr: this marks
// what the function calls as such for a while.
//
// What Clang cannot evaluate, such as a call to a C function, is no error. The summary counts those functions.

#include "common.hpp"

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Basic/DiagnosticAST.h>
#include <clang/Lex/Lexer.h>
#include <clang/Sema/Sema.h>

#include <random>

using namespace clang;

namespace av
{
  namespace
  {
    constexpr const char *FALSE_CONDITION = "au_false_condition";
    constexpr unsigned STEPS = 200'000; // For one call.

    // Everything that a function may call, as far as it is known here.
    struct Reached : RecursiveASTVisitor<Reached>
    {
      std::vector<const FunctionDecl *> todo;
      std::set<const FunctionDecl *> seen;
      std::set<llvm::APInt, bool (*)(const llvm::APInt &, const llvm::APInt &)> numbers{
          [](const llvm::APInt &a, const llvm::APInt &b) { return a.ult(b); }};
      std::set<SourceLocation> float_divisions;
      std::set<SourceLocation> stops; // Where the program stops itself, as in the checks of the standard library.
      std::set<std::string> texts;    // And the characters.
      bool reading_numbers = true;
      Unit *unit = nullptr;

      auto shouldVisitImplicitCode() const -> bool
      {
        return true;
      }

      auto shouldVisitTemplateInstantiations() const -> bool
      {
        return true;
      }

      auto add(const FunctionDecl *f) -> void
      {
        const FunctionDecl *with_body = nullptr;
        if (f && f->hasBody(with_body) && !with_body->isDependentContext() && seen.insert(with_body).second)
          todo.push_back(with_body);
      }

      auto add_destructor(QualType type) -> void
      {
        const CXXRecordDecl *r = type.isNull() ? nullptr : type->getBaseElementTypeUnsafe()->getAsCXXRecordDecl();
        if (r && r->hasDefinition())
          add(r->getDestructor());
      }

      auto VisitDeclRefExpr(DeclRefExpr *e) -> bool
      {
        add(dyn_cast<FunctionDecl>(e->getDecl()));
        return true;
      }

      auto VisitMemberExpr(MemberExpr *e) -> bool
      {
        add(dyn_cast<FunctionDecl>(e->getMemberDecl()));
        return true;
      }

      auto VisitCXXConstructExpr(CXXConstructExpr *e) -> bool
      {
        add(e->getConstructor());
        add_destructor(e->getType());
        return true;
      }

      auto VisitVarDecl(VarDecl *v) -> bool
      {
        add_destructor(v->getType());
        return true;
      }

      auto VisitCXXDefaultArgExpr(CXXDefaultArgExpr *e) -> bool
      {
        return TraverseStmt(e->getExpr());
      }

      auto VisitCXXDefaultInitExpr(CXXDefaultInitExpr *e) -> bool
      {
        return TraverseStmt(e->getExpr());
      }

      auto VisitLambdaExpr(LambdaExpr *e) -> bool
      {
        add(e->getCallOperator());
        return true;
      }

      auto VisitIntegerLiteral(IntegerLiteral *e) -> bool
      {
        if (reading_numbers && numbers.size() < 32)
          numbers.insert(e->getValue().zextOrTrunc(128));
        return true;
      }

      auto VisitCharacterLiteral(CharacterLiteral *e) -> bool
      {
        if (reading_numbers && texts.size() < 32 && e->getValue() < 256)
          texts.insert(std::string(1, static_cast<char>(e->getValue())));
        return true;
      }

      auto VisitStringLiteral(StringLiteral *e) -> bool
      {
        if (reading_numbers && texts.size() < 32 && e->isOrdinary() && e->getLength() < 40)
          texts.insert(e->getString().str());
        return true;
      }

      auto VisitCallExpr(CallExpr *e) -> bool
      {
        const FunctionDecl *f = e->getBuiltinCallee() != 0 ? e->getDirectCallee() : nullptr;
        if (f && (f->getName() == "__builtin_trap" || f->getName() == "__builtin_verbose_trap" ||
                  f->getName() == "__builtin_unreachable"))
          stops.insert(e->getExprLoc());
        return true;
      }

      // Clang calls it undefined, but computers and the sanitizers do not.
      auto VisitBinaryOperator(BinaryOperator *e) -> bool
      {
        if (e->getType()->isFloatingType() && (e->getOpcode() == BO_Div || e->getOpcode() == BO_DivAssign))
          float_divisions.insert(e->getExprLoc());
        return true;
      }

      auto run(const FunctionDecl *f) -> void
      {
        TraverseStmt(f->getBody()); // First, for its numbers and texts.
        add(f);
        while (!todo.empty() && seen.size() < 5000)
        {
          const FunctionDecl *next = todo.back();
          todo.pop_back();
          reading_numbers = is_ours(*unit, next);
          if (const auto *c = dyn_cast<CXXConstructorDecl>(next))
            for (const CXXCtorInitializer *i : c->inits())
              TraverseStmt(i->getInit());
          if (const auto *d = dyn_cast<CXXDestructorDecl>(next))
          {
            for (const FieldDecl *field : d->getParent()->fields())
              add_destructor(field->getType());
            for (const CXXBaseSpecifier &b : d->getParent()->bases())
              add_destructor(b.getType());
          }
          TraverseStmt(next->getBody());
        }
      }
    };

    // The places where a condition mentions one of the variables.
    struct Uses : RecursiveASTVisitor<Uses>
    {
      std::vector<const VarDecl *> variables;
      std::vector<std::pair<DeclRefExpr *, size_t>> found;

      auto shouldVisitImplicitCode() const -> bool
      {
        return true;
      }

      auto VisitDeclRefExpr(DeclRefExpr *e) -> bool
      {
        for (size_t i = 0; i < variables.size(); ++i)
          if (e->getDecl() == variables[i])
            found.emplace_back(e, i);
        return true;
      }
    };

    // What a std::span<const T>, std::string_view or au::StringView leads to. Nothing for other classes.
    auto viewed(const ASTContext &ctx, QualType type) -> QualType
    {
      const CXXRecordDecl *r = type->getAsCXXRecordDecl();
      if (!r || !r->hasDefinition())
        return {};
      if (r->getQualifiedNameAsString() == "au::StringView")
        return ctx.CharTy.withConst();
      const auto *s = dyn_cast<ClassTemplateSpecializationDecl>(r);
      if (!s || !r->isInStdNamespace() || (r->getName() != "span" && r->getName() != "basic_string_view"))
        return {};
      const TemplateArgumentList &args = s->getTemplateArgs();
      const QualType to = args[0].getAsType();
      if (r->getName() == "basic_string_view")
        return ctx.hasSameType(to, ctx.CharTy) ? to.withConst() : QualType();
      // Only a span of any length, that nobody can write through.
      return to.isConstQualified() && args[1].getAsIntegral().isAllOnes() ? to : QualType();
    }

    // What the items of a std::vector or std::string, or of an au::String, are. Nothing for other classes. The value of
    // one is kept as a pointer to an array that is always there, because memory cannot outlive an evaluation.
    auto owned(const ASTContext &ctx, QualType type) -> QualType
    {
      const auto *s = dyn_cast_or_null<ClassTemplateSpecializationDecl>(type->getAsCXXRecordDecl());
      if (!s)
        return {};
      const std::string name = s->getQualifiedNameAsString();
      if (name == "au::containers::BasicString")
        return ctx.CharTy.withConst();
      if (!s->isInStdNamespace() || (s->getName() != "vector" && s->getName() != "basic_string"))
        return {};
      const QualType of = s->getTemplateArgs()[0].getAsType();
      if (s->getName() == "vector")
        return of->isBooleanType() ? QualType() : of.withConst();
      return ctx.hasSameType(of, ctx.CharTy) ? of.withConst() : QualType();
    }

    struct Condition
    {
      const Stmt *stmt = nullptr;
      const Expr *expr = nullptr;
      std::vector<std::pair<DeclRefExpr *, size_t>> uses; // The last variable is the result.
    };

    struct Failure
    {
      SourceLocation at;
      std::string text;
      std::string result;
      std::vector<Note> notes;
    };

    enum class Outcome
    {
      Held,
      Refused, // By an AU_REQUIRES.
      Unknown,
      Failed,
    };

    // A result that is wrong on purpose, to see if the AU_ENSURES of a function notice.
    enum class Change
    {
      More,
      Less,
      Zero,
      Other,   // The other bool, or the next value of an enum.
      Empty,   // A text or a list with nothing in it.
      Shorter, // Without the last item.
    };

    // The most calls whose result is changed. More hardly ever tell more.
    constexpr unsigned MOST_CHANGED = 40;

    class Trial
    {
  public:
      Trial(Unit &unit, FunctionDecl *f) : m_unit(unit), m_ctx(unit.ctx), m_f(f)
      {
      }

      ~Trial()
      {
        for (const auto &[f, kind] : m_marked)
          f->setConstexprKind(kind);
        for (const auto &[f, body] : m_bodies)
          f->setBody(body);
      }

      Trial(const Trial &) = delete;
      auto operator=(const Trial &) -> Trial & = delete;

      std::string unknown; // Why Clang could not evaluate it, the last time that it could not.
      unsigned accepted = 0;
      unsigned examples = 0;
      bool quiet = false; // Only to see whether the function can be tried.

      // Whether each AU_EXAMPLE is true. Returns false if that is not known for one of them.
      auto check_examples(const std::vector<const Stmt *> &specs) -> bool
      {
        for (const Stmt *s : specs)
        {
          const VarDecl *result = nullptr;
          if (spec_kind(s) == Spec::Example)
            m_examples.push_back({s, spec_condition(m_unit, m_f, s, result), {}});
        }
        prepare({});
        const auto wrong = [&](const Condition &c, std::string text, std::vector<Note> notes) -> void {
          m_unit.error(c.stmt->getBeginLoc(), "runtime", said(c.stmt->getBeginLoc()) + text, std::move(notes));
        };
        bool all_known = true;
        for (const Condition &c : m_examples)
        {
          APValue value;
          SmallVector<PartialDiagnosticAt> notes;
          Failure why;
          if (c.expr && evaluate(c.expr, value, notes) && value.isInt())
          {
            ++examples;
            if (value.getInt() == 0)
              wrong(c, what_it_is(c.expr), {});
          }
          else if (c.expr && judge(notes, why) == Outcome::Failed)
          {
            ++examples;
            wrong(c, ", because " + why.text, {m_unit.note(why.at, "here")});
          }
          else
            all_known = false;
        }
        return all_known;
      }

      auto run(const std::vector<const Stmt *> &specs, unsigned count) -> bool
      {
        if (!can_take(m_f) || !read(specs))
          return false;
        prepare({});
        m_values = values_of(m_f, QualType());

        std::mt19937_64 random(1); // The same every time.
        unsigned slow = 0;
        const unsigned tries = m_f->getNumParams() == 0 ? 1 : count * 50;
        std::set<std::vector<std::string>> before;
        for (unsigned i = 0; i < tries && accepted < count && slow < 3; ++i)
        {
          const std::vector<APValue> inputs = choose(i, random);
          if (!before.insert(shown(inputs)).second)
            continue;
          Failure why;
          const Outcome o = attempt(inputs, why);
          if (o == Outcome::Held || o == Outcome::Failed)
            ++accepted;
          if (o == Outcome::Unknown && m_slow)
            ++slow;
          if (o == Outcome::Failed && !quiet)
          {
            report(simpler(inputs, why), why);
            return true;
          }
          if (quiet && accepted != 0)
            return true;
          if (o == Outcome::Held && wants_changes(specs))
          {
            const std::string before_changes = unknown;
            change_result(inputs);
            unknown = before_changes;
          }
        }
        report_weak();
        if (accepted == 0 && unknown.empty())
          unknown = "no value was found that its AU_REQUIRES accepts";
        return accepted != 0;
      }

      // Values for the parameters that every AU_REQUIRES accepts, if some were found.
      auto accepted_values(const std::vector<const Stmt *> &specs) -> std::optional<std::vector<APValue>>
      {
        if (!can_take(m_f) || needs_memory(m_f) || !read(specs))
          return std::nullopt;
        prepare({});
        m_values = values_of(m_f, QualType());
        std::mt19937_64 random(1);
        for (unsigned i = 0; i < (m_f->getNumParams() == 0 ? 1 : 20'000); ++i)
        {
          std::vector<APValue> inputs = choose(i, random);
          std::vector<VarDecl *> variables;
          for (size_t p = 0; p < inputs.size(); ++p)
            variables.push_back(variable(inputs[p], m_f->getParamDecl(static_cast<unsigned>(p))->getType()));
          if (std::all_of(m_requires.begin(), m_requires.end(),
                          [&](const Condition &c) { return holds(c, variables).value_or(false); }))
            return inputs;
          if (m_slow)
            return std::nullopt;
        }
        return std::nullopt;
      }

  protected:
      Unit &m_unit;
      ASTContext &m_ctx;
      FunctionDecl *m_f;
      std::vector<Condition> m_requires;
      std::vector<Condition> m_ensures;
      std::vector<Condition> m_examples;
      std::vector<std::vector<APValue>> m_values; // For each parameter, the simplest ones first.
      std::vector<std::pair<FunctionDecl *, ConstexprSpecKind>> m_marked;
      std::vector<std::pair<FunctionDecl *, Stmt *>> m_bodies;
      std::set<SourceLocation> m_float_divisions;
      std::set<SourceLocation> m_stops;
      bool m_slow = false;

      // How often the AU_ENSURES did not notice each change.
      struct Noticed
      {
        unsigned tried = 0;
        unsigned missed = 0;
        std::string example; // The first time.
      };

      std::map<Change, Noticed> m_changes;
      unsigned m_changed = 0;
      std::vector<FunctionDecl *> m_result_functions; // size() and pop_back() of what the function returns.
      std::vector<llvm::APInt> m_numbers;             // Those in the function.
      std::vector<std::string> m_texts;
      std::map<const FunctionDecl *, std::vector<std::vector<APValue>>> m_values_of;

      // The values to try for each parameter of `f`, or for an object of type `made` if there is no function.
      auto values_of(const FunctionDecl *f, QualType made) -> const std::vector<std::vector<APValue>> &
      {
        const auto [it, added] = m_values_of.try_emplace(f);
        if (!added)
          return it->second;
        const auto add = [&](QualType type) -> void {
          it->second.push_back(values(type.getNonReferenceType().getCanonicalType().getUnqualifiedType(), m_numbers));
        };
        if (!f)
          add(made);
        else
          for (const ParmVarDecl *p : f->parameters())
            if (is_text(f, p))
              it->second.push_back(texts(p->getType().getUnqualifiedType()));
            else
              add(p->getType());
        return it->second;
      }

      // Whether a parameter is AU_NULL_TERMINATED, so that it takes a string literal.
      static auto is_text(const FunctionDecl *f, const ParmVarDecl *p) -> bool
      {
        const QualType type = p->getType();
        return type->isPointerType() && type->getPointeeType().isConstQualified() &&
               type->getPointeeType()->isCharType() &&
               terminated_text(f).find("text " + std::to_string(p->getFunctionScopeIndex()) + ";") != std::string::npos;
      }

      auto texts(QualType type) const -> std::vector<APValue>
      {
        std::vector<APValue> all;
        for (const StringRef text : {"", "a", "abc", "-12", "Hello, world"})
        {
          APValue value;
          SmallVector<PartialDiagnosticAt> notes;
          if (evaluate(literal(text, type), value, notes))
            all.push_back(std::move(value));
        }
        return all;
      }

      // A pointer to text in the program.
      auto literal(StringRef text, QualType type) const -> Expr *
      {
        const QualType array = m_ctx.getStringLiteralArrayType(m_ctx.CharTy, static_cast<unsigned>(text.size()));
        Expr *e = StringLiteral::Create(m_ctx, text, StringLiteralKind::Ordinary, false, array, m_f->getLocation());
        return ImplicitCastExpr::Create(m_ctx, type, CK_ArrayToPointerDecay, e, nullptr, VK_PRValue,
                                        FPOptionsOverride());
      }

      // Text of the kind that programs often get wrong, and then some that is put together from what the function
      // itself has in it.
      auto view_texts() const -> std::vector<std::string>
      {
        std::vector<std::string> all = {"",
                                        "a",
                                        "0",
                                        "1",
                                        "-1",
                                        "-0",
                                        "+1",
                                        " ",
                                        "a b",
                                        " a",
                                        "a ",
                                        "ab",
                                        "aba",
                                        "12",
                                        "007",
                                        "a  b",
                                        "a\n",
                                        "a\r\n",
                                        "\t",
                                        "a\tb",
                                        "-",
                                        ".",
                                        "1.5",
                                        "a,b,",
                                        "a=1",
                                        "(1+2)",
                                        "\xc3\xa9",
                                        std::string(1, '\0'),
                                        "9223372036854775807",
                                        "9223372036854775808",
                                        std::string(65, 'a')};
        std::vector<std::string> parts = {"a", "b", "1", "0", "23", " ", "-"};
        parts.insert(parts.end(), m_texts.begin(), m_texts.end());
        parts.insert(parts.end(), m_texts.begin(), m_texts.end()); // More often than the others.
        std::vector<std::string> own;
        for (const std::string &t : m_texts)
          for (const std::string &one : {t, "a" + t + "b", t + t, t + "1", "1" + t})
            own.push_back(one);
        std::mt19937_64 random(3);
        for (size_t i = 0; i < 200; ++i)
        {
          if (i < own.size())
            all.push_back(own[i]);
          std::string text;
          for (uint64_t n = 2 + random() % (3 + i / 20); n != 0; --n)
            text += parts[static_cast<size_t>(random()) % parts.size()];
          all.push_back(std::move(text));
        }
        return all;
      }

      // Which items to put into each list. The kinds of list that find most mistakes take turns, so that a few tries
      // have something of each: every item alone, the same one twice, only numbers below 0, sorted ones, and any
      // others.
      static auto choose_lists(const std::vector<APValue> &items, std::mt19937_64 &random)
          -> std::vector<std::vector<size_t>>
      {
        if (items.empty())
          return {};
        std::vector<std::vector<size_t>> all = {{}, {0}};
        std::vector<size_t> negative;
        for (size_t i = 0; i < items.size(); ++i)
          if (items[i].isInt() && items[i].getInt().isNegative())
            negative.push_back(i);
        const auto less = [&](size_t a, size_t b) -> bool {
          return items[a].isInt() && items[b].isInt() ? items[a].getInt() < items[b].getInt() : a < b;
        };
        for (size_t i = 0; i < 80; ++i)
        {
          const auto some = [&](const std::vector<size_t> *from, size_t size) -> std::vector<size_t> {
            std::vector<size_t> list(size);
            const size_t most = std::min<size_t>(from ? from->size() : items.size(), 4 + i);
            for (size_t &x : list)
            {
              x = static_cast<size_t>(random()) % most;
              if (from)
                x = (*from)[x];
            }
            return list;
          };
          const size_t size = 2 + static_cast<size_t>(random()) % (2 + i / 8);
          if (i > 0 && i < items.size())
            all.push_back({i});
          all.push_back(some(nullptr, size));
          if (i < items.size())
            all.push_back({i, i});
          if (!negative.empty())
            all.push_back(some(&negative, 1 + size / 2));
          std::vector<size_t> sorted = some(nullptr, size + 1);
          std::sort(sorted.begin(), sorted.end(), less);
          if (i % 2 == 1)
            std::reverse(sorted.begin(), sorted.end());
          all.push_back(std::move(sorted));
        }
        return all;
      }

      // Views of texts or lists that stay.
      auto views(QualType type, QualType of, const std::vector<llvm::APInt> &numbers) const -> std::vector<APValue>
      {
        const SourceLocation loc = m_f->getLocation();
        const QualType pointer = m_ctx.getPointerType(of);
        std::vector<APValue> all;
        const auto add = [&](Expr *start, size_t size) -> void {
          Expr *count = IntegerLiteral::Create(m_ctx, llvm::APInt(m_ctx.getIntWidth(m_ctx.getSizeType()), size),
                                               m_ctx.getSizeType(), loc);
          SmallVector<Expr *, 2> args;
          if (start) // An empty list comes from the default constructor.
            args = {start, count};
          const ExprResult made =
              m_unit.sema.BuildCXXTypeConstructExpr(m_ctx.getTrivialTypeSourceInfo(type, loc), loc, args, loc, false);
          APValue value;
          SmallVector<PartialDiagnosticAt> notes;
          if (!made.isInvalid() && evaluate(made.get(), value, notes))
            all.push_back(std::move(value));
        };
        const bool owns = !owned(m_ctx, type).isNull();
        const auto keep = [&](Expr *start, size_t size) -> void {
          if (!owns)
            return add(start, size);
          APValue value;
          SmallVector<PartialDiagnosticAt> notes;
          if (!start)
            all.emplace_back(llvm::APSInt::get(0)); // An empty one.
          else if (evaluate(start, value, notes))
            all.push_back(std::move(value));
        };
        const StringRef called = type->getAsCXXRecordDecl()->getName();
        if (of->isCharType() && called != "span" && called != "vector")
        {
          for (const std::string &text : view_texts())
            keep(literal(text, pointer), text.size());
          return all;
        }
        const std::vector<APValue> items = values(of.getCanonicalType().getUnqualifiedType(), numbers);
        std::mt19937_64 random(4);
        for (const std::vector<size_t> &chosen : choose_lists(items, random))
        {
          const size_t size = chosen.size();
          APValue array(APValue::UninitArray(), static_cast<unsigned>(size), static_cast<unsigned>(size));
          for (size_t n = 0; n < size; ++n)
            array.getArrayInitializedElt(static_cast<unsigned>(n)) = items[chosen[n]];
          if (size == 0)
          {
            keep(nullptr, 0);
            continue;
          }
          const QualType list =
              m_ctx.getConstantArrayType(of, llvm::APInt(64, size), nullptr, ArraySizeModifier::Normal, 0);
          keep(ImplicitCastExpr::Create(m_ctx, pointer, CK_ArrayToPointerDecay, name(variable(array, list)), nullptr,
                                        VK_PRValue, FPOptionsOverride()),
               size);
        }
        return all;
      }

      // An expression that makes a vector or a string from what views() kept for it: T(items, items + size).
      auto make_owned(const APValue &value, QualType type) const -> Expr *
      {
        const SourceLocation loc = m_f->getLocation();
        const QualType of = owned(m_ctx, type);
        SmallVector<Expr *, 2> args;
        if (value.isLValue())
        {
          uint64_t size = 0;
          if (const auto *e = value.getLValueBase().dyn_cast<const Expr *>())
            size = cast<StringLiteral>(e)->getLength();
          else
            size = m_ctx.getAsConstantArrayType(value.getLValueBase().get<const ValueDecl *>()->getType())
                       ->getSize()
                       .getZExtValue();
          Expr *start = constant(value, m_ctx.getPointerType(of));
          Expr *count = IntegerLiteral::Create(m_ctx, llvm::APInt(m_ctx.getIntWidth(m_ctx.getSizeType()), size),
                                               m_ctx.getSizeType(), loc);
          if (type->getAsCXXRecordDecl()->getName() == "vector")
            count = BinaryOperator::Create(m_ctx, start, count, BO_Add, start->getType(), VK_PRValue, OK_Ordinary, loc,
                                           FPOptionsOverride());
          args = {start, count};
        }
        const ExprResult made = m_unit.sema.BuildCXXTypeConstructExpr(
            m_ctx.getTrivialTypeSourceInfo(type.getUnqualifiedType(), loc), loc, args, loc, false);
        return made.isInvalid() ? nullptr : made.get();
      }

      // Whether a parameter needs memory of its own.
      auto is_owned(const ParmVarDecl *p) const -> bool
      {
        return !owned(m_ctx, p->getType().getNonReferenceType()).isNull();
      }

      auto needs_memory(const FunctionDecl *f) const -> bool
      {
        return f && llvm::any_of(f->parameters(), [&](const ParmVarDecl *p) { return is_owned(p); });
      }

      // The functions behind such parameters, which prepare() would not find in any body.
      auto owned_functions(const FunctionDecl *f) const -> std::vector<FunctionDecl *>
      {
        std::vector<FunctionDecl *> all;
        std::vector<QualType> types;
        for (const ParmVarDecl *p : f ? f->parameters() : ArrayRef<ParmVarDecl *>())
          types.push_back(p->getType().getNonReferenceType().getUnqualifiedType());
        if (f && !m_ensures.empty())
          types.push_back(f->getReturnType().getNonReferenceType().getUnqualifiedType());
        for (const QualType type : types)
        {
          if (owned(m_ctx, type).isNull())
            continue;
          const QualType of = owned(m_ctx, type);
          Expr *none = new (m_ctx) CXXNullPtrLiteralExpr(m_ctx.NullPtrTy, m_f->getLocation());
          none = ImplicitCastExpr::Create(m_ctx, m_ctx.getPointerType(of), CK_NullToPointer, none, nullptr, VK_PRValue,
                                          FPOptionsOverride());
          Expr *second = none;
          if (type->getAsCXXRecordDecl()->getName() != "vector")
            second = IntegerLiteral::Create(m_ctx, llvm::APInt(m_ctx.getIntWidth(m_ctx.getSizeType()), 0),
                                            m_ctx.getSizeType(), m_f->getLocation());
          for (const bool empty : {true, false})
          {
            SmallVector<Expr *, 2> args;
            if (!empty)
              args = {none, second};
            const ExprResult made =
                m_unit.sema.BuildCXXTypeConstructExpr(m_ctx.getTrivialTypeSourceInfo(type, m_f->getLocation()),
                                                      m_f->getLocation(), args, m_f->getLocation(), false);
            if (made.isInvalid())
              continue;
            const Expr *e = made.get()->IgnoreImplicit();
            if (const auto *cast = dyn_cast<CXXFunctionalCastExpr>(e))
              e = cast->getSubExpr()->IgnoreImplicit();
            if (const auto *c = dyn_cast<CXXConstructExpr>(e))
              all.push_back(c->getConstructor());
          }
          if (CXXDestructorDecl *d = m_unit.sema.LookupDestructor(type->getAsCXXRecordDecl()))
          {
            m_unit.sema.MarkFunctionReferenced(m_f->getLocation(), d);
            all.push_back(d);
          }
        }
        if (f && !m_ensures.empty() && !owned(m_ctx, f->getReturnType().getUnqualifiedType()).isNull())
          for (const char *called : {"size", "pop_back"})
            if (CXXMethodDecl *m = plain_member(f->getReturnType(), called))
              all.push_back(m);
        for (FunctionDecl *f : all)
          if (!f->hasBody() && f->isTemplateInstantiation())
            m_unit.sema.InstantiateFunctionDefinition(m_f->getLocation(), f, true, true);
        return all;
      }

      // A member function without parameters.
      auto plain_member(QualType type, StringRef called) const -> CXXMethodDecl *
      {
        const CXXRecordDecl *r = type->getAsCXXRecordDecl();
        if (!r)
          return nullptr;
        for (NamedDecl *d : r->lookup(&m_ctx.Idents.get(called)))
          if (auto *m = dyn_cast<CXXMethodDecl>(d); m && m->getNumParams() == 0 && !m->isStatic())
            return m;
        return nullptr;
      }

      auto call(VarDecl *object, CXXMethodDecl *m, ArrayRef<Expr *> args) const -> Expr *
      {
        Expr *member =
            MemberExpr::CreateImplicit(m_ctx, name(object), false, m, m_ctx.BoundMemberTy, VK_PRValue, OK_Ordinary);
        return CXXMemberCallExpr::Create(m_ctx, member, args, m->getReturnType().getNonLValueExprType(m_ctx),
                                         Expr::getValueKindForType(m->getReturnType()), m_f->getLocation(),
                                         FPOptionsOverride());
      }

      auto name(ValueDecl *d) const -> Expr *
      {
        return DeclRefExpr::Create(m_ctx, NestedNameSpecifierLoc(), SourceLocation(), d, false, m_f->getLocation(),
                                   d->getType().getNonReferenceType(), VK_LValue);
      }

      auto number(unsigned n) const -> Expr *
      {
        return IntegerLiteral::Create(m_ctx, llvm::APInt(m_ctx.getIntWidth(m_ctx.IntTy), n), m_ctx.IntTy,
                                      m_f->getLocation());
      }

      // if (!condition) return n;
      auto unless(Expr *condition, unsigned n) const -> Stmt *
      {
        const SourceLocation loc = m_f->getLocation();
        return IfStmt::Create(m_ctx, loc, IfStatementKind::Ordinary, nullptr, nullptr, condition, loc, loc,
                              new (m_ctx) NullStmt(loc), loc, ReturnStmt::Create(m_ctx, loc, number(n), nullptr));
      }

      auto local(FunctionDecl *in, const char *called, QualType type, Expr *init) const -> VarDecl *
      {
        const SourceLocation loc = m_f->getLocation();
        auto *v = VarDecl::Create(m_ctx, in, loc, loc, &m_ctx.Idents.get(called), type, nullptr, SC_None);
        v->setInit(init);
        return v;
      }

      auto declare(VarDecl *v) const -> Stmt *
      {
        return new (m_ctx) DeclStmt(DeclGroupRef(v), m_f->getLocation(), m_f->getLocation());
      }

      auto can_take(const FunctionDecl *f) -> bool
      {
        for (const ParmVarDecl *p : f->parameters())
          if (is_text(f, p))
            continue;
          else if (!can_make(p->getType().getNonReferenceType()) ||
                   (p->getType()->isReferenceType() && !p->getType().getNonReferenceType().isConstQualified()))
          {
            unknown = "no values can be made for '" + p->getNameAsString() + "'";
            return false;
          }
        return true;
      }

      // A public class of numbers, or a number.
      auto can_make(QualType type, bool nested = false) const -> bool
      {
        type = type.getCanonicalType();
        if (type.isVolatileQualified())
          return false;
        if (const auto *e = type->getAsEnumDecl())
          return e->isComplete() && !e->enumerators().empty();
        if (type->isIntegerType())
          return !type->isBitIntType() && m_ctx.getIntWidth(type) <= 128;
        if (const QualType of = viewed(m_ctx, type.getUnqualifiedType()); !of.isNull())
          return !nested && can_make(of.getUnqualifiedType(), true);
        if (const QualType of = owned(m_ctx, type.getUnqualifiedType()); !of.isNull())
          return !nested && can_make(of.getUnqualifiedType(), true);
        const CXXRecordDecl *r = type->getAsCXXRecordDecl();
        if (nested || !r || !r->hasDefinition() || !r->isAggregate() || r->isUnion() || r->getNumBases() != 0 ||
            !r->hasTrivialDestructor() || !r->hasTrivialCopyConstructor() || r->field_empty())
          return false;
        return std::all_of(r->field_begin(), r->field_end(), [&](const FieldDecl *f) {
          return !f->isBitField() && !f->getType()->isReferenceType() && can_make(f->getType(), true);
        });
      }

      static auto uses_in(const FunctionDecl *f, const Expr *condition, const VarDecl *result)
          -> std::vector<std::pair<DeclRefExpr *, size_t>>
      {
        Uses uses;
        uses.variables.assign(f->param_begin(), f->param_end());
        if (result)
          uses.variables.push_back(result);
        uses.TraverseStmt(const_cast<Expr *>(condition));
        return std::move(uses.found);
      }

      auto read(const std::vector<const Stmt *> &specs) -> bool
      {
        for (const Stmt *s : specs)
        {
          const Spec kind = spec_kind(s);
          if (kind != Spec::Requires && kind != Spec::Ensures)
            continue;
          const auto *m = dyn_cast<CXXMethodDecl>(m_f);
          if (kind == Spec::Ensures && ((m_f->getReturnType()->isReferenceType() && (!m || m->isStatic())) ||
                                        m_f->getReturnType()->isVoidType()))
          {
            unknown = "it returns a reference";
            return false;
          }
          const VarDecl *result = nullptr;
          Condition c;
          c.stmt = s;
          c.expr = spec_condition(m_unit, m_f, s, result);
          if (!c.expr)
          {
            unknown = "its conditions cannot be read";
            return false;
          }
          c.uses = uses_in(m_f, c.expr, result);
          (kind == Spec::Requires ? m_requires : m_ensures).push_back(std::move(c));
        }
        return true;
      }

      // Results that are wrong, if there are any for this type.
      auto changed(const APValue &result, QualType type) const -> std::vector<std::pair<Change, APValue>>
      {
        std::vector<std::pair<Change, APValue>> all;
        type = type.getNonReferenceType().getCanonicalType().getUnqualifiedType();
        if (!result.isInt())
        {
          if (!viewed(m_ctx, type).isNull())
            if (const std::vector<APValue> some = values(type, {});
                !some.empty() && shown(some.front(), type) != shown(result, type))
              all.emplace_back(Change::Empty, some.front());
          return all;
        }
        const llvm::APSInt &n = result.getInt();
        if (type->isBooleanType())
          all.emplace_back(Change::Other, APValue(sized(llvm::APSInt::get(n == 0 ? 1 : 0), type)));
        else if (type->isEnumeralType())
        {
          const std::vector<APValue> some = values(type, {});
          for (size_t i = 0; i < some.size() && all.empty(); ++i)
            if (some[i].getInt() == n && some[(i + 1) % some.size()].getInt() != n)
              all.emplace_back(Change::Other, some[(i + 1) % some.size()]);
        }
        else if (type->isIntegerType())
        {
          const auto add = [&](Change change, const llvm::APInt &other) -> void {
            all.emplace_back(change, APValue(llvm::APSInt(other, n.isUnsigned())));
          };
          if (!(n.isSigned() ? n.isMaxSignedValue() : n.isMaxValue()))
            add(Change::More, n + 1);
          if (!(n.isSigned() ? n.isMinSignedValue() : n.isMinValue()))
            add(Change::Less, n - 1);
          if (n != 0)
            add(Change::Zero, llvm::APInt(n.getBitWidth(), 0));
        }
        return all;
      }

      auto wants_changes(const std::vector<const Stmt *> &specs) const -> bool
      {
        // An example says what the result is, so nothing else has to.
        return !quiet && !m_ensures.empty() && m_changed < MOST_CHANGED &&
               llvm::none_of(specs, [](const Stmt *s) { return spec_kind(s) == Spec::Example; });
      }

      auto count_change(Change change, bool missed, const std::string &call, const std::string &result,
                        const std::string &other) -> void
      {
        Noticed &n = m_changes[change];
        ++n.tried;
        if (!missed)
          return;
        ++n.missed;
        if (!n.example.empty())
          return;
        n.example = call + (result.empty() ? " returns some items" : " returns " + result);
        if (change == Change::Empty)
          n.example += ", and an empty result would be right too";
        else if (change == Change::Shorter)
          n.example += ", and its result without the last item would be right too";
        else
          n.example += ", and " + other + " would be right too";
      }

      // Says so if nearly every wrong result of one kind would be right for the AU_ENSURES. One that says what never
      // happens, such as `r < size`, also notices some of them.
      auto report_weak() -> void
      {
        for (const auto &[change, n] : m_changes)
          if (n.tried >= 5 && n.missed * 4 >= n.tried * 3)
          {
            const SourceLocation at = m_ensures.front().stmt->getBeginLoc();
            m_unit.warning(at, "weak-goal",
                           "this also holds for wrong results. " + n.example + ", in " + std::to_string(n.missed) +
                               " of " + std::to_string(n.tried) + " calls");
            return;
          }
      }

      auto shown_call(const std::vector<APValue> &inputs) const -> std::string
      {
        return m_f->getNameAsString() + "(" + llvm::join(shown(inputs), ", ") + ")";
      }

      // After a call whose result was right: whether the AU_ENSURES would notice a wrong one.
      auto change_result(const std::vector<APValue> &inputs) -> void
      {
        ++m_changed;
        const QualType returns = m_f->getReturnType();
        const QualType plain = returns.getNonReferenceType().getUnqualifiedType();
        const std::string call = shown_call(inputs);
        SmallVector<PartialDiagnosticAt> notes;
        if (!owned(m_ctx, plain).isNull())
        {
          for (const Change change : {Change::Empty, Change::Shorter})
          {
            APValue value;
            notes.clear();
            if (evaluate_inside(inputs, Ask::Conditions, m_ctx.IntTy, Instead{change, nullptr}, value, notes) &&
                value.isInt() && value.getInt() != NOTHING_TO_CHANGE)
              count_change(change, value.getInt() == 0, call, "", "");
          }
          return;
        }
        APValue result;
        if (needs_memory(m_f))
        {
          if (!plain->isIntegralOrEnumerationType() || !evaluate_inside(inputs, Ask::Result, plain, {}, result, notes))
            return;
          for (const auto &[change, other] : changed(result, plain))
          {
            APValue value;
            notes.clear();
            if (evaluate_inside(inputs, Ask::Conditions, m_ctx.IntTy, Instead{change, &other}, value, notes) &&
                value.isInt())
              count_change(change, value.getInt() == 0, call, shown(result, plain), shown(other, plain));
          }
          return;
        }
        if (!m_last_result)
          return;
        result = *m_last_result;
        std::vector<VarDecl *> variables;
        for (size_t i = 0; i < inputs.size(); ++i)
          variables.push_back(variable(inputs[i], m_f->getParamDecl(static_cast<unsigned>(i))->getType()));
        variables.push_back(nullptr);
        for (const auto &[change, other] : changed(result, plain))
        {
          variables.back() = variable(other, returns);
          bool known = true;
          bool right = true;
          for (const Condition &c : m_ensures)
          {
            const auto kept = holds(c, variables);
            known = known && kept.has_value();
            right = right && kept.value_or(false);
          }
          if (known || !right)
            count_change(change, right, call, shown(result, plain), shown(other, plain));
        }
      }

      // ", because f(2) is 5" for `f(2) == 4`, if the left side is a number or the like.
      auto what_it_is(const Expr *condition) const -> std::string
      {
        const Expr *e = condition;
        while (true)
        {
          const Expr *inner = e->IgnoreParenImpCasts();
          if (const auto *c = dyn_cast<FullExpr>(inner))
            inner = c->getSubExpr();
          else if (const auto *c = dyn_cast<ExplicitCastExpr>(inner))
            inner = c->getSubExpr();
          if (inner == e)
            break;
          e = inner;
        }
        const auto *compared = dyn_cast<BinaryOperator>(e);
        if (!compared || !compared->isComparisonOp())
          return "";
        const Expr *left = compared->getLHS();
        const QualType type = left->IgnoreParenImpCasts()->getType().getNonReferenceType().getUnqualifiedType();
        APValue value;
        SmallVector<PartialDiagnosticAt> notes;
        if (!left->getType()->isIntegralOrEnumerationType() || !evaluate(left, value, notes) || !value.isInt())
          return "";
        const StringRef text =
            Lexer::getSourceText(spelled(left->getSourceRange()), m_ctx.getSourceManager(), m_ctx.getLangOpts());
        const APValue plain(sized(value.getInt(), type));
        return ", because " + (text.empty() ? "it" : text.str()) + " is " + shown(plain, type);
      }

      // The place of something in the arguments of a macro, where it was written.
      auto spelled(SourceRange range) const -> CharSourceRange
      {
        const auto &sm = m_ctx.getSourceManager();
        return CharSourceRange::getTokenRange(sm.getSpellingLoc(range.getBegin()), sm.getSpellingLoc(range.getEnd()));
      }

      auto prepare(const std::vector<FunctionDecl *> &others) -> void
      {
        Reached reached;
        for (const FunctionDecl *f : others)
          reached.add(f);
        for (const FunctionDecl *f : owned_functions(m_f))
          reached.add(f);
        reached.unit = &m_unit;
        for (const auto *all : {&m_requires, &m_ensures, &m_examples})
          for (const Condition &c : *all)
            if (c.expr)
              reached.TraverseStmt(const_cast<Expr *>(c.expr));
        reached.run(m_f);
        m_float_divisions = std::move(reached.float_divisions);
        m_stops = std::move(reached.stops);
        for (const FunctionDecl *f : reached.seen)
        {
          auto *changed = const_cast<FunctionDecl *>(f);
          if (is_macro_helper(f) && (f->getNameAsString() == "requires_" || f->getNameAsString() == "assert_"))
            check_when_called(changed);
          if (!f->isConstexpr())
          {
            m_marked.emplace_back(changed, f->getConstexprKind());
            changed->setConstexprKind(ConstexprSpecKind::Constexpr);
          }
        }
        m_numbers.assign(reached.numbers.begin(), reached.numbers.end());
        m_texts.assign(reached.texts.begin(), reached.texts.end());
      }

      // Makes the function behind AU_REQUIRES or AU_ASSERT look at its condition: `if (!f()) au_false_condition();`.
      // Clang cannot evaluate a function without a body, and says so.
      auto check_when_called(FunctionDecl *helper) -> void
      {
        ParmVarDecl *p = helper->getParamDecl(0);
        const CXXRecordDecl *lambda = p->getType().getNonReferenceType()->getAsCXXRecordDecl();
        CXXMethodDecl *call = lambda && lambda->isLambda() ? lambda->getLambdaCallOperator() : nullptr;
        if (!call)
          return;
        const SourceLocation loc = helper->getLocation();
        const auto name = [&](ValueDecl *d) -> Expr * {
          return DeclRefExpr::Create(m_ctx, NestedNameSpecifierLoc(), SourceLocation(), d, false, loc,
                                     d->getType().getNonReferenceType(), VK_LValue);
        };
        const auto function = [&](FunctionDecl *f) -> Expr * {
          return ImplicitCastExpr::Create(m_ctx, m_ctx.getPointerType(f->getType()), CK_FunctionToPointerDecay, name(f),
                                          nullptr, VK_PRValue, FPOptionsOverride());
        };
        Expr *holds = CXXOperatorCallExpr::Create(m_ctx, OO_Call, function(call), {name(p)}, m_ctx.BoolTy, VK_PRValue,
                                                  loc, FPOptionsOverride());
        const QualType type = m_ctx.getFunctionType(m_ctx.VoidTy, {}, FunctionProtoType::ExtProtoInfo());
        auto *stop = FunctionDecl::Create(m_ctx, m_ctx.getTranslationUnitDecl(), loc, loc,
                                          DeclarationName(&m_ctx.Idents.get(FALSE_CONDITION)), type, nullptr, SC_None);
        Expr *stopping =
            CallExpr::Create(m_ctx, function(stop), {}, m_ctx.VoidTy, VK_PRValue, loc, FPOptionsOverride());
        Stmt *checked = IfStmt::Create(m_ctx, loc, IfStatementKind::Ordinary, nullptr, nullptr, holds, loc, loc,
                                       new (m_ctx) NullStmt(loc), loc, stopping);
        m_bodies.emplace_back(helper, helper->getBody());
        helper->setBody(CompoundStmt::Create(m_ctx, {checked}, FPOptionsOverride(), loc, loc));
      }

      auto values(QualType type, const std::vector<llvm::APInt> &numbers) const -> std::vector<APValue>
      {
        if (const QualType of = viewed(m_ctx, type); !of.isNull())
          return views(type, of, numbers);
        if (const QualType of = owned(m_ctx, type); !of.isNull())
          return views(type, of, numbers);
        if (const CXXRecordDecl *r = type->getAsCXXRecordDecl())
        {
          // The simplest values of all fields together, then the same position in every field, and then mixed.
          std::vector<std::vector<APValue>> fields;
          size_t longest = 0;
          for (const FieldDecl *f : r->fields())
          {
            fields.push_back(values(f->getType().getCanonicalType().getUnqualifiedType(), numbers));
            longest = std::max(longest, fields.back().size());
          }
          std::vector<APValue> all;
          std::mt19937_64 random(2);
          const size_t few = std::min<size_t>(64, size_t{1} << std::min<size_t>(fields.size() * 2, 6));
          for (size_t i = 0; i < few + longest * 4; ++i)
          {
            APValue v(APValue::UninitStruct(), 0, static_cast<unsigned>(fields.size()));
            for (size_t f = 0; f < fields.size(); ++f)
              v.getStructField(static_cast<unsigned>(f)) =
                  fields[f][(i < few             ? (f < 3 ? i >> (f * 2) & 3 : 0)
                             : i < few + longest ? i - few
                                                 : static_cast<size_t>(random())) %
                            fields[f].size()];
            all.push_back(std::move(v));
          }
          return all;
        }
        std::vector<APValue> all;
        if (const EnumDecl *e = type->getAsEnumDecl())
        {
          for (const EnumConstantDecl *c : e->enumerators())
            all.emplace_back(sized(c->getInitVal(), type));
          return all;
        }
        std::vector<llvm::APInt> plain;
        const unsigned width = m_ctx.getIntWidth(type);
        const bool is_signed = type->isSignedIntegerOrEnumerationType();
        const auto add = [&](llvm::APInt n) -> void {
          n = n.zextOrTrunc(width);
          if (std::find(plain.begin(), plain.end(), n) == plain.end())
            plain.push_back(std::move(n));
        };
        for (const uint64_t n : {0, 1, 2, 3, 4, 7, 8, 10, 16, 100})
          add(llvm::APInt(128, n));
        if (is_signed)
          for (const uint64_t n : {1, 2, 8, 100})
            add(-llvm::APInt(128, n));
        for (const llvm::APInt &n : numbers)
          for (const llvm::APInt &near : {n, n + 1, n - 1})
            add(near);
        const llvm::APInt most = is_signed ? llvm::APInt::getSignedMaxValue(width) : llvm::APInt::getMaxValue(width);
        add(most);
        add(most - 1);
        if (is_signed)
        {
          add(llvm::APInt::getSignedMinValue(width));
          add(llvm::APInt::getSignedMinValue(width) + 1);
        }
        for (unsigned bit = 5; bit < width; ++bit)
          add(llvm::APInt::getOneBitSet(width, bit));
        for (const llvm::APInt &n : plain)
          all.emplace_back(llvm::APSInt(n, !is_signed));
        return all;
      }

      auto sized(const llvm::APSInt &n, QualType type) const -> llvm::APSInt
      {
        llvm::APSInt out = n.extOrTrunc(m_ctx.getIntWidth(type));
        out.setIsSigned(type->isSignedIntegerOrEnumerationType());
        return out;
      }

      // Sometimes changes number `p` of the values to one that no list has.
      auto vary(std::vector<APValue> &all, std::mt19937_64 &random, bool is_enum, size_t p) const -> void
      {
        if (!all[p].isInt() || is_enum)
          return;
        llvm::APSInt &n = all[p].getInt();
        const uint64_t how = random() % 4;
        if (how == 0) // Any number, of any size.
        {
          const llvm::APInt any = llvm::APInt(128, {random(), random()}).zextOrTrunc(n.getBitWidth());
          n = llvm::APSInt(any.lshr(static_cast<unsigned>(random() % n.getBitWidth())), n.isUnsigned());
        }
        else if (how == 1 && p > 0 && all[p - 1].isInt()) // Close to the parameter before it.
          n = llvm::APSInt(all[p - 1].getInt().extOrTrunc(n.getBitWidth()) + (random() % 3) - 1, n.isUnsigned());
      }

      // Try number `i`: first the simplest values of all parameters together, and then more and more mixed.
      auto choose(unsigned i, std::mt19937_64 &random) const -> std::vector<APValue>
      {
        std::vector<APValue> all;
        size_t rest = i;
        for (const std::vector<APValue> &v : m_values)
        {
          const size_t few = m_values.size() == 1 ? v.size() : std::min<size_t>(v.size(), 6);
          all.push_back(v[rest % few]);
          rest /= few;
        }
        if (rest == 0)
          return all;
        for (size_t p = 0; p < all.size(); ++p)
        {
          const std::vector<APValue> &v = m_values[p];
          all[p] = v[static_cast<size_t>(random()) % v.size()];
          vary(all, random,
               m_f->getParamDecl(static_cast<unsigned>(p))->getType().getNonReferenceType()->isEnumeralType(), p);
        }
        return all;
      }

      auto shown(const APValue &value, QualType type) const -> std::string
      {
        if (const EnumDecl *e = type->getAsEnumDecl(); e && value.isInt())
          for (const EnumConstantDecl *c : e->enumerators())
            if (llvm::APSInt::isSameValue(c->getInitVal(), value.getInt()))
              return (e->isScoped() ? e->getNameAsString() + "::" : "") + c->getNameAsString();
        if (value.isLValue())
          if (const auto *e = value.getLValueBase().dyn_cast<const Expr *>())
            if (const auto *s = dyn_cast<StringLiteral>(e))
              return "\"" + s->getString().str() + "\"";
        if (!viewed(m_ctx, type).isNull() && value.isStruct())
          return shown_view(value);
        if (!owned(m_ctx, type).isNull())
        {
          APValue one(APValue::UninitStruct(), 0, 1);
          one.getStructField(0) = value;
          return shown_view(one);
        }
        return value.getAsString(m_ctx, type);
      }

      // The text or list behind a view: whatever its fields lead to, or those of a base class in Microsoft's library.
      auto shown_view(const APValue &value) const -> std::string
      {
        for (unsigned i = 0; i < value.getStructNumBases(); ++i)
          if (const APValue &base = value.getStructBase(i); base.isStruct())
            if (std::string inside = shown_view(base); inside != "{}")
              return inside;
        for (unsigned i = 0; i < value.getStructNumFields(); ++i)
        {
          const APValue &field = value.getStructField(i);
          if (field.isStruct())
            if (std::string inside = shown_view(field); inside != "{}")
              return inside;
          if (!field.isLValue())
            continue;
          if (const auto *e = field.getLValueBase().dyn_cast<const Expr *>())
            if (const auto *s = dyn_cast<StringLiteral>(e))
            {
              std::string text;
              llvm::raw_string_ostream out(text);
              s->outputString(out);
              return text;
            }
          const auto *d = field.getLValueBase().dyn_cast<const ValueDecl *>();
          const auto *v = d ? dyn_cast<VarDecl>(d) : nullptr;
          if (const APValue *list = v ? v->getEvaluatedValue() : nullptr)
            return list->getAsString(m_ctx, v->getType());
        }
        return "{}";
      }

      auto shown(const std::vector<APValue> &inputs) const -> std::vector<std::string>
      {
        std::vector<std::string> all;
        for (size_t i = 0; i < inputs.size(); ++i)
          all.push_back(shown(inputs[i], m_f->getParamDecl(static_cast<unsigned>(i))->getType().getNonReferenceType()));
        return all;
      }

      // An expression with this value.
      auto constant(const APValue &value, QualType type) const -> Expr *
      {
        auto *nothing = new (m_ctx) OpaqueValueExpr(m_f->getLocation(), type, VK_PRValue);
        return ConstantExpr::Create(m_ctx, nothing, value);
      }

      // A constant with this value.
      auto variable(const APValue &value, QualType type) const -> VarDecl *
      {
        type = type.getNonReferenceType().getUnqualifiedType();
        const SourceLocation loc = m_f->getLocation();
        auto *v = VarDecl::Create(m_ctx, m_ctx.getTranslationUnitDecl(), loc, loc, &m_ctx.Idents.get("au_input"),
                                  type.withConst(), nullptr, SC_Static);
        v->setConstexpr(true);
        v->setInit(constant(value, type));
        SmallVector<PartialDiagnosticAt> notes;
        v->checkForConstantInitialization(notes);
        return v;
      }

      auto evaluate(const Expr *e, APValue &value, SmallVectorImpl<PartialDiagnosticAt> &notes) const -> bool
      {
        Expr::EvalResult result;
        result.Diag = &notes;
        if (!e->EvaluateAsConstantExpr(result, m_ctx) || result.HasSideEffects || !notes.empty())
          return false;
        value = std::move(result.Val);
        return true;
      }

      // Whether a condition is true with these variables. Nothing if that cannot be known.
      auto holds(const Condition &c, const std::vector<VarDecl *> &variables) -> std::optional<bool>
      {
        std::vector<ValueDecl *> before;
        for (const auto &[use, i] : c.uses)
        {
          before.push_back(use->getDecl());
          use->setDecl(variables[i]);
        }
        APValue value;
        SmallVector<PartialDiagnosticAt> notes;
        const bool known = evaluate(c.expr, value, notes) && value.isInt();
        for (size_t i = 0; i < c.uses.size(); ++i)
          c.uses[i].first->setDecl(before[i]);
        if (!known)
        {
          note_unknown(notes);
          return std::nullopt;
        }
        return value.getInt() != 0;
      }

      auto attempt(const std::vector<APValue> &inputs, Failure &why) -> Outcome
      {
        m_slow = false;
        m_last_result.reset();
        const CXXRecordDecl *returned = m_f->getReturnType()->getAsCXXRecordDecl();
        if (needs_memory(m_f) || (returned && !returned->hasTrivialDestructor()))
          return attempt_inside(inputs, why);
        std::vector<VarDecl *> variables;
        for (size_t i = 0; i < inputs.size(); ++i)
          variables.push_back(variable(inputs[i], m_f->getParamDecl(static_cast<unsigned>(i))->getType()));
        for (const Condition &c : m_requires)
        {
          const auto accepts = holds(c, variables);
          if (!accepts)
            return Outcome::Unknown;
          if (!*accepts)
            return Outcome::Refused;
        }

        const SourceLocation loc = m_f->getLocation();
        std::vector<Expr *> args;
        for (size_t i = 0; i < inputs.size(); ++i)
        {
          const QualType type = m_f->getParamDecl(static_cast<unsigned>(i))->getType();
          args.push_back(type->isReferenceType()
                             ? DeclRefExpr::Create(m_ctx, NestedNameSpecifierLoc(), SourceLocation(), variables[i],
                                                   false, loc, variables[i]->getType(), VK_LValue)
                             : constant(inputs[i], type.getUnqualifiedType()));
        }
        Expr *name = DeclRefExpr::Create(m_ctx, NestedNameSpecifierLoc(), SourceLocation(), m_f, false, loc,
                                         m_f->getType(), VK_LValue);
        name = ImplicitCastExpr::Create(m_ctx, m_ctx.getPointerType(m_f->getType()), CK_FunctionToPointerDecay, name,
                                        nullptr, VK_PRValue, FPOptionsOverride());
        const QualType returns = m_f->getReturnType();
        const Expr *call = CallExpr::Create(m_ctx, name, args, returns.getNonReferenceType(),
                                            Expr::getValueKindForType(returns), loc, FPOptionsOverride());
        APValue result;
        SmallVector<PartialDiagnosticAt> notes;
        if (!evaluate(call, result, notes))
          return judge(notes, why);
        if (m_ensures.empty())
          return Outcome::Held;
        variables.push_back(variable(result, returns));
        for (const Condition &c : m_ensures)
        {
          const auto kept = holds(c, variables);
          if (!kept)
            return Outcome::Unknown;
          if (!*kept)
          {
            why = {c.stmt->getBeginLoc(), said(c.stmt->getBeginLoc()), shown(result, returns), {}};
            return Outcome::Failed;
          }
        }
        m_last_result = std::move(result);
        return Outcome::Held;
      }

      // Adds a parameter to a function that is built for a try, and gives what to pass for it.
      auto pass(FunctionDecl *in, std::vector<Stmt *> &body, const APValue &value, const ParmVarDecl *p,
                std::vector<VarDecl *> &variables) const -> Expr *
      {
        const QualType type = p->getType();
        if (!is_owned(p))
        {
          variables.push_back(variable(value, type));
          return type->isReferenceType() ? name(variables.back()) : constant(value, type.getUnqualifiedType());
        }
        const QualType plain = type.getNonReferenceType().getUnqualifiedType();
        Expr *made = make_owned(value, plain);
        if (!made)
          return nullptr;
        variables.push_back(local(in, "input", plain.withConst(), made));
        body.push_back(declare(variables.back()));
        return type->isReferenceType() ? name(variables.back()) : make_owned(value, plain);
      }

      // Like attempt(), where a parameter or the result needs memory. It cannot outlive an evaluation, so everything is
      // in one: `const T input(...); auto r = f(input); if (!(r > 0)) return 1; return 0;`.
      auto attempt_inside(const std::vector<APValue> &inputs, Failure &why) -> Outcome
      {
        const QualType returns = m_f->getReturnType();
        APValue value;
        SmallVector<PartialDiagnosticAt> notes;
        if (!evaluate_inside(inputs, Ask::Conditions, m_ctx.IntTy, {}, value, notes) || !value.isInt())
          return judge(notes, why);
        const auto code = static_cast<unsigned>(value.getInt().getZExtValue());
        if (code == 0)
          return Outcome::Held;
        const SourceLocation at = m_ensures[code - 1].stmt->getBeginLoc();
        why = {at, said(at), "", {}};
        const QualType plain = returns.getNonReferenceType().getUnqualifiedType();
        if (plain->isIntegralOrEnumerationType() && evaluate_inside(inputs, Ask::Result, plain, {}, value, notes))
          why.result = shown(value, plain);
        return Outcome::Failed;
      }

      enum class Ask
      {
        Conditions, // 0 if all of them are true, or the number of the first one that is not.
        Result,
      };

      // What takes the place of the result, or happens to it.
      struct Instead
      {
        Change change = Change::Empty;
        const APValue *value = nullptr; // For a number or the like.
      };

      static constexpr unsigned NOTHING_TO_CHANGE = 999;
      std::optional<APValue> m_last_result; // Of attempt(), if it was right.

      auto evaluate_inside(const std::vector<APValue> &inputs, Ask ask, QualType type, std::optional<Instead> instead,
                           APValue &value, SmallVectorImpl<PartialDiagnosticAt> &notes) -> bool
      {
        const bool only_result = ask == Ask::Result;
        const SourceLocation loc = m_f->getLocation();
        const QualType returns = m_f->getReturnType();
        const QualType signature = m_ctx.getFunctionType(type, {}, FunctionProtoType::ExtProtoInfo());
        auto *f = FunctionDecl::Create(m_ctx, m_ctx.getTranslationUnitDecl(), loc, loc,
                                       DeclarationName(&m_ctx.Idents.get("au_trial")), signature, nullptr, SC_Static);
        std::vector<Stmt *> body;
        std::vector<VarDecl *> variables;
        std::vector<Expr *> args;
        for (size_t i = 0; i < inputs.size(); ++i)
        {
          args.push_back(pass(f, body, inputs[i], m_f->getParamDecl(static_cast<unsigned>(i)), variables));
          if (!args.back())
            return false;
        }
        Expr *function =
            ImplicitCastExpr::Create(m_ctx, m_ctx.getPointerType(m_f->getType()), CK_FunctionToPointerDecay, name(m_f),
                                     nullptr, VK_PRValue, FPOptionsOverride());
        Expr *called = CallExpr::Create(m_ctx, function, args, returns.getNonLValueExprType(m_ctx),
                                        Expr::getValueKindForType(returns), loc, FPOptionsOverride());
        std::vector<std::pair<DeclRefExpr *, ValueDecl *>> names;
        if (only_result)
        {
          if (called->isGLValue())
            called = ImplicitCastExpr::Create(m_ctx, type, CK_LValueToRValue, called, nullptr, VK_PRValue,
                                              FPOptionsOverride());
          body.push_back(ReturnStmt::Create(m_ctx, loc, called, nullptr));
        }
        else
        {
          if (m_ensures.empty())
            body.push_back(called);
          else if (instead && !instead->value)
          {
            // `T all = f(input); if (!all.size()) return 999; all.pop_back();`, or `const T r;` after it.
            const QualType plain = returns.getUnqualifiedType();
            CXXMethodDecl *size = plain_member(plain, "size");
            CXXMethodDecl *shorten = plain_member(plain, "pop_back");
            const std::vector<APValue> some = values(plain.getCanonicalType(), {});
            Expr *nothing = some.empty() ? nullptr : make_owned(some.front(), plain);
            if (!size || !shorten || !nothing)
              return false;
            VarDecl *all = local(f, "all", plain, called);
            body.push_back(declare(all));
            Expr *filled = ImplicitCastExpr::Create(m_ctx, m_ctx.BoolTy, CK_IntegralToBoolean, call(all, size, {}),
                                                    nullptr, VK_PRValue, FPOptionsOverride());
            body.push_back(unless(filled, NOTHING_TO_CHANGE));
            variables.push_back(all);
            if (instead->change == Change::Shorter)
              body.push_back(call(all, shorten, {}));
            else
            {
              variables.back() = local(f, "r", plain, nothing);
              body.push_back(declare(variables.back()));
            }
          }
          else if (instead)
            variables.push_back(variable(*instead->value, returns));
          else
          {
            variables.push_back(local(f, "r", returns, called));
            body.push_back(declare(variables.back()));
          }
          for (size_t i = 0; i < m_ensures.size(); ++i)
          {
            for (const auto &[use, which] : m_ensures[i].uses)
            {
              names.emplace_back(use, use->getDecl());
              use->setDecl(variables[which]);
            }
            body.push_back(unless(const_cast<Expr *>(m_ensures[i].expr), static_cast<unsigned>(i + 1)));
          }
          body.push_back(ReturnStmt::Create(m_ctx, loc, number(0), nullptr));
        }
        f->setBody(CompoundStmt::Create(m_ctx, body, FPOptionsOverride(), loc, loc));
        f->setConstexprKind(ConstexprSpecKind::Constexpr);
        Expr *pointer = ImplicitCastExpr::Create(m_ctx, m_ctx.getPointerType(signature), CK_FunctionToPointerDecay,
                                                 name(f), nullptr, VK_PRValue, FPOptionsOverride());
        const bool done =
            evaluate(CallExpr::Create(m_ctx, pointer, {}, type, VK_PRValue, loc, FPOptionsOverride()), value, notes);
        for (auto n = names.rbegin(); n != names.rend(); ++n)
          n->first->setDecl(n->second);
        return done;
      }

      auto text_of(const PartialDiagnosticAt &n) const -> std::string
      {
        SmallString<256> text;
        n.second.EmitToString(m_unit.sema.getDiagnostics(), text);
        return text.str().str();
      }

      auto note_unknown(ArrayRef<PartialDiagnosticAt> notes) -> void
      {
        m_slow = !notes.empty() && notes.front().second.getDiagID() == diag::note_constexpr_step_limit_exceeded;
        const unsigned id = notes.empty() ? 0 : notes.front().second.getDiagID();
        if (m_slow)
          unknown = "it takes too long";
        else if (id == diag::note_constexpr_invalid_function)
        {
          const std::string text = text_of(notes.front());
          const StringRef name = StringRef(text).split('\'').second.split('\'').first;
          unknown = "Clang cannot evaluate '" + name.str() + "'";
        }
        else if (id == diag::note_constexpr_modify_global || id == diag::note_constexpr_ltor_non_constexpr ||
                 id == diag::note_constexpr_ltor_non_const_int || id == diag::note_constexpr_access_mutable)
          unknown = "it uses a global variable";
        else
          unknown = "Clang cannot evaluate it";
      }

      // Whether the function did something wrong, or only something that Clang cannot evaluate.
      auto judge(ArrayRef<PartialDiagnosticAt> notes, Failure &why) -> Outcome
      {
        static const std::set<unsigned> wrong = {
            diag::note_constexpr_overflow,       diag::note_expr_divide_by_zero,
            diag::note_constexpr_negative_shift, diag::note_constexpr_large_shift,
            diag::note_constexpr_access_null,    diag::note_constexpr_access_past_end,
            diag::note_constexpr_access_uninit,  diag::note_constexpr_access_deleted_object,
            diag::note_constexpr_array_index,    diag::note_constexpr_dereferencing_null,
            diag::note_constexpr_double_delete,  diag::note_constexpr_double_destroy,
            diag::note_constexpr_no_return,      diag::note_constexpr_memcpy_null,
            diag::note_constexpr_memcpy_overlap,
        };
        if (notes.empty())
        {
          note_unknown(notes);
          return Outcome::Unknown;
        }
        const PartialDiagnosticAt &first = notes.front();
        const std::string text = text_of(first);
        if (StringRef(text).contains(FALSE_CONDITION) && notes.size() > 1)
        {
          why = {notes[1].first, said(notes[1].first), "", {}};
          if (notes.size() > 2 && notes[2].first == m_f->getLocation() &&
              StringRef(why.text).starts_with("AU_REQUIRES"))
            return Outcome::Refused;
          if (notes.size() > 2 && notes[2].first != m_f->getLocation()) // Which is the call that was made up.
            why.notes.push_back(m_unit.note(notes[2].first, "called from here"));
          return Outcome::Failed;
        }
        const bool stops = m_stops.count(first.first) != 0 || StringRef(text).contains("__glibcxx_assert_fail") ||
                           StringRef(text).contains("_invoke_watson");
        if ((!stops && !wrong.count(first.second.getDiagID())) || m_float_divisions.count(first.first))
        {
          note_unknown(notes);
          return Outcome::Unknown;
        }
        const StringRef said = StringRef(text)
                                   .split(" is not allowed in a constant expression")
                                   .first.split(" in a constant expression")
                                   .first;
        why = {first.first, stops ? "this stops the program" : said.str(), "", {}};
        // In the library, the place that called it says more.
        const auto &sm = m_ctx.getSourceManager();
        for (const PartialDiagnosticAt &n : notes.drop_front())
          if (n.first.isValid() && sm.isInSystemHeader(why.at))
            why.at = n.first;
        if (why.at.isInvalid() || sm.isInSystemHeader(why.at))
          why.at = m_f->getLocation();
        return Outcome::Failed;
      }

      // "AU_ENSURES failed: r > x", from where the macro stands.
      auto said(SourceLocation loc) const -> std::string
      {
        const auto &sm = m_ctx.getSourceManager();
        const CharSourceRange range = sm.getExpansionRange(loc);
        StringRef text = Lexer::getSourceText(range, sm, m_ctx.getLangOpts());
        const auto [name, rest] = text.split('(');
        StringRef condition = rest.drop_back(rest.ends_with(")") ? 1 : 0);
        if (name.trim() == "AU_ENSURES")
          condition = condition.split(',').second;
        return name.trim().str() + " failed: " + condition.trim().str();
      }

      // The first values, or the shortest texts and lists.
      auto simplest(const std::vector<APValue> &all, QualType type) const -> std::vector<const APValue *>
      {
        std::vector<const APValue *> some;
        for (const APValue &v : all)
          some.push_back(&v);
        type = type.getUnqualifiedType();
        const bool has_size = !viewed(m_ctx, type).isNull() || !owned(m_ctx, type).isNull();
        if (has_size)
        {
          std::map<const APValue *, size_t> sizes;
          for (const APValue *v : some)
            sizes[v] = shown(*v, type).size();
          std::stable_sort(some.begin(), some.end(),
                           [&](const APValue *a, const APValue *b) { return sizes[a] < sizes[b]; });
        }
        some.resize(std::min<size_t>(some.size(), has_size ? 100 : 40));
        return some;
      }

      // Replaces the inputs by simpler ones that fail too.
      auto simpler(std::vector<APValue> inputs, Failure &why) -> std::vector<APValue>
      {
        for (size_t p = 0; p < inputs.size(); ++p)
        {
          const std::string now = shown(inputs)[p];
          for (const APValue *value :
               simplest(m_values[p], m_f->getParamDecl(static_cast<unsigned>(p))->getType().getNonReferenceType()))
          {
            std::vector<APValue> other = inputs;
            other[p] = *value;
            if (shown(other)[p] == now)
              break;
            Failure again;
            if (attempt(other, again) != Outcome::Failed || again.at != why.at)
              continue;
            inputs = std::move(other);
            why = std::move(again);
            break;
          }
        }
        return inputs;
      }

      auto report(const std::vector<APValue> &inputs, Failure &why) -> void
      {
        std::string call = m_f->getNameAsString() + "(";
        for (const std::string &s : shown(inputs))
          call += (call.back() == '(' ? "" : ", ") + s;
        call += ")";
        if (!why.result.empty())
          m_unit.error(why.at, "runtime", why.text + ", because " + call + " returns " + why.result);
        else
        {
          why.notes.push_back(m_unit.note(m_f->getLocation(), "its conditions allow this call"));
          m_unit.error(why.at, "runtime", why.text + ", in " + call, std::move(why.notes));
        }
      }
    };

    // A member function is called on objects that are made as its users would: with a public constructor, and then some
    // public functions. Clang has to evaluate all of that together, so this builds a function for each try:
    //
    //   T x(1, 2); if (!x.au_invariant_9()) return 1000; x.push(3); ... auto &&r = x.f(4); if (!(r > 0)) return 1;
    //   return 0;
    class MemberTrial : public Trial
    {
  public:
      MemberTrial(Unit &unit, CXXMethodDecl *m) : Trial(unit, m), m_class(m->getParent())
      {
      }

      auto run(const std::vector<const Stmt *> &specs, unsigned count) -> bool
      {
        if (!can_take(m_f) || !read(specs))
          return false;
        if (!find_operations())
        {
          unknown = "no object can be made";
          return false;
        }
        for (const Condition &c : m_ensures)
        {
          ThisUses uses;
          uses.TraverseStmt(const_cast<Expr *>(c.expr));
          m_this.push_back(std::move(uses.found));
        }
        prepare(m_all);

        std::mt19937_64 random(1);
        unsigned slow = 0;
        std::set<std::string> before;
        for (unsigned i = 0; i < count * 20 && accepted < count && slow < 3; ++i)
        {
          std::vector<Operation> plan = choose_plan(i, random);
          if (!before.insert(shown(plan)).second)
            continue;
          Failure why;
          const Outcome o = attempt(plan, why);
          if (o == Outcome::Unknown && m_slow)
            ++slow;
          // The mistake of another function must not hide one in this function.
          if (o == Outcome::Failed && !quiet && m_unit.results.tried_errors.count(place_of(why)) != 0)
            continue;
          if (o == Outcome::Held || o == Outcome::Failed)
            ++accepted;
          if (quiet && accepted != 0)
            return true;
          if (o == Outcome::Held && wants_changes(specs))
          {
            const std::string before_changes = unknown;
            change_result(plan);
            unknown = before_changes;
          }
          if (o != Outcome::Failed)
            continue;
          make_simpler(plan, why);
          if (m_unit.results.tried_errors.insert(place_of(why)).second)
            report(plan, why);
          if (plan.back().f == m_f)
            return true;
        }
        report_weak();
        if (accepted == 0 && unknown.empty())
          unknown = "no value was found that its AU_REQUIRES accepts";
        return accepted != 0;
      }

  private:
      struct Operation
      {
        FunctionDecl *f = nullptr; // None for a struct that is made from its fields.
        std::vector<APValue> args;
      };

      struct ThisUses : RecursiveASTVisitor<ThisUses>
      {
        std::vector<Stmt **> found;

        auto shouldVisitImplicitCode() const -> bool
        {
          return true;
        }

        auto VisitStmt(Stmt *s) -> bool
        {
          for (Stmt *&child : s->children())
            if (isa_and_nonnull<CXXThisExpr>(child))
              found.push_back(&child);
          return true;
        }
      };

      static constexpr unsigned INVARIANT = 1000; // Results from here on: which operation broke which invariant.

      CXXRecordDecl *m_class;
      std::vector<FunctionDecl *> m_makers;
      std::vector<FunctionDecl *> m_steps;
      std::vector<FunctionDecl *> m_all;
      std::vector<const CXXMethodDecl *> m_invariants;
      std::vector<std::vector<Stmt **>> m_this;                         // For each AU_ENSURES.
      std::map<const FunctionDecl *, std::vector<Condition>> m_accepts; // What the constructors require.

      auto object_type() const -> QualType
      {
        return m_ctx.getCanonicalTagType(m_class);
      }

      auto find_operations() -> bool
      {
        if (m_class->isAbstract() || m_class->isUnion() || m_class->isLambda() || m_class->getNumVBases() != 0)
          return false;
        const SourceLocation loc = m_f->getLocation();
        m_invariants = invariants_of(m_class);
        for (const CXXMethodDecl *i : m_invariants)
          if (!i->hasBody() && i->isTemplateInstantiation())
            m_unit.sema.InstantiateFunctionDefinition(loc, const_cast<CXXMethodDecl *>(i), true, true);
        const bool is_maker = isa<CXXConstructorDecl>(m_f);
        if (is_maker)
          m_makers.push_back(m_f);
        else if (can_make(object_type()))
          m_makers.push_back(nullptr);
        else
          for (NamedDecl *d : m_unit.sema.LookupConstructors(m_class))
          {
            auto *c = dyn_cast<CXXConstructorDecl>(d);
            if (!c || c->getAccess() != AS_public || c->isDeleted() || c->isCopyOrMoveConstructor() ||
                caller_promise(c) || !can_take(c))
              continue;
            if (c->isDefaulted())
              m_unit.sema.MarkFunctionReferenced(loc, c);
            if (c->hasBody() || c->isTrivial())
              m_makers.push_back(c);
          }
        unknown.clear();
        if (m_makers.empty())
          return false;
        if (CXXDestructorDecl *d = m_unit.sema.LookupDestructor(m_class); d && !d->isTrivial())
        {
          m_unit.sema.MarkFunctionReferenced(loc, d);
          m_all.push_back(d);
        }
        if (!is_maker)
          for (CXXMethodDecl *m : m_class->methods())
            if (keeps_invariant(m) && !isa<CXXConstructorDecl>(m) && !m->isImplicit() && !m->isDeleted() &&
                !m->isVariadic() && m->hasBody() && !caller_promise(m) && can_take(m))
              m_steps.push_back(m);
        unknown.clear();
        for (const auto &some : {m_makers, m_steps})
          for (FunctionDecl *f : some)
            if (f)
              m_all.push_back(f);
        for (const CXXMethodDecl *i : m_invariants)
          m_all.push_back(const_cast<CXXMethodDecl *>(i));
        const std::vector<FunctionDecl *> own = m_all;
        for (const FunctionDecl *f : own)
          for (FunctionDecl *other : owned_functions(f))
            m_all.push_back(other);
        for (const FunctionDecl *f : m_makers)
          if (const auto *body = f ? dyn_cast_or_null<CompoundStmt>(f->getBody()) : nullptr)
            for (const Stmt *s : body->body())
            {
              const Spec kind = spec_kind(s);
              if (kind == Spec::None)
                break;
              const VarDecl *result = nullptr;
              const Expr *condition = kind == Spec::Requires ? spec_condition(m_unit, f, s, result) : nullptr;
              if (condition)
                m_accepts[f].push_back({s, condition, uses_in(f, condition, nullptr)});
            }
        return true;
      }

      auto choose_args(const FunctionDecl *f, unsigned i, std::mt19937_64 &random) -> std::vector<APValue>
      {
        std::vector<APValue> all;
        const size_t most = 2 + i / 8; // Simple values first.
        for (const std::vector<APValue> &v : values_of(f, object_type()))
        {
          all.push_back(v[static_cast<size_t>(random()) % std::min(v.size(), most)]);
          if (random() % 8 == 0)
            vary(all, random,
                 f && f->getParamDecl(static_cast<unsigned>(all.size() - 1))
                          ->getType()
                          .getNonReferenceType()
                          ->isEnumeralType(),
                 all.size() - 1);
        }
        return all;
      }

      auto choose_plan(unsigned i, std::mt19937_64 &random) -> std::vector<Operation>
      {
        std::vector<Operation> plan;
        FunctionDecl *maker = m_makers[i % m_makers.size()];
        plan.push_back({maker, choose_args(maker, i, random)});
        if (isa<CXXConstructorDecl>(m_f))
          return plan;
        for (uint64_t steps = m_steps.empty() ? 0 : random() % 5; steps != 0; --steps)
        {
          FunctionDecl *f = m_steps[static_cast<size_t>(random()) % m_steps.size()];
          plan.push_back({f, choose_args(f, i, random)});
        }
        plan.push_back({m_f, choose_args(m_f, i, random)});
        return plan;
      }

      auto shown_args(const Operation &o) const -> std::string
      {
        std::string all;
        for (size_t i = 0; i < o.args.size(); ++i)
          all +=
              (i == 0 ? "" : ", ") +
              Trial::shown(o.args[i], o.f ? o.f->getParamDecl(static_cast<unsigned>(i))->getType().getNonReferenceType()
                                          : object_type());
        return all;
      }

      // Such as "Stack x; x.push(1); x.top()".
      auto shown(const std::vector<Operation> &plan) const -> std::string
      {
        std::string all;
        for (const Operation &o : plan)
          if (const std::string args = shown_args(o); &o == &plan.front())
            all = m_class->getNameAsString() + " x" + (args.empty() ? "" : o.f ? "(" + args + ")" : args);
          else
            all += "; x." + o.f->getNameAsString() + "(" + args + ")";
        return all;
      }

      auto change_result(const std::vector<Operation> &plan) -> void
      {
        const QualType plain = m_f->getReturnType().getNonReferenceType().getUnqualifiedType();
        APValue result;
        SmallVector<PartialDiagnosticAt> notes;
        ++m_changed;
        if (!plain->isIntegralOrEnumerationType() || !evaluate_plan(plan, true, result, notes))
          return;
        for (const auto &[change, other] : changed(result, plain))
        {
          APValue value;
          notes.clear();
          if (evaluate_plan(plan, false, value, notes, &other) && value.isInt())
            count_change(change, value.getInt() == 0, shown(plan), Trial::shown(result, plain),
                         Trial::shown(other, plain));
        }
      }

      // Evaluates all of `plan`. With `only_result`, the value is what the last call returns, and nothing is checked.
      // `instead` takes the place of what the last call returns.
      auto evaluate_plan(const std::vector<Operation> &plan, bool only_result, APValue &value,
                         SmallVectorImpl<PartialDiagnosticAt> &notes, const APValue *instead = nullptr) -> bool
      {
        const SourceLocation loc = m_f->getLocation();
        const QualType returns =
            only_result ? m_f->getReturnType().getNonReferenceType().getUnqualifiedType() : m_ctx.IntTy;
        const QualType type = m_ctx.getFunctionType(returns, {}, FunctionProtoType::ExtProtoInfo());
        auto *f = FunctionDecl::Create(m_ctx, m_ctx.getTranslationUnitDecl(), loc, loc,
                                       DeclarationName(&m_ctx.Idents.get("au_trial")), type, nullptr, SC_Static);
        std::vector<Stmt *> body;
        VarDecl *object = nullptr;
        VarDecl *result = nullptr;
        std::vector<VarDecl *> inputs;              // Of the last call.
        const bool complete = plan.back().f == m_f; // Not if a simpler plan ends before that.
        for (size_t at = 0; at < plan.size(); ++at)
        {
          const Operation &o = plan[at];
          const bool last = at + 1 == plan.size();
          std::vector<Expr *> args;
          inputs.clear();
          for (size_t i = 0; o.f && i < o.args.size(); ++i)
          {
            args.push_back(pass(f, body, o.args[i], o.f->getParamDecl(static_cast<unsigned>(i)), inputs));
            if (!args.back())
              return false;
          }
          if (at == 0)
          {
            Expr *init = nullptr;
            if (auto *c = cast_or_null<CXXConstructorDecl>(o.f))
              init = CXXConstructExpr::Create(m_ctx, object_type(), loc, c, false, args, false, false, false,
                                              c->isDefaultConstructor() && !c->isUserProvided(),
                                              CXXConstructionKind::Complete, SourceRange(loc));
            else
              init = constant(o.args.front(), object_type());
            object = local(f, "x", object_type(), init);
            body.push_back(declare(object));
          }
          else
          {
            Expr *called = call(object, cast<CXXMethodDecl>(o.f), args);
            if (last && only_result)
            {
              if (called->isGLValue())
                called = ImplicitCastExpr::Create(m_ctx, returns, CK_LValueToRValue, called, nullptr, VK_PRValue,
                                                  FPOptionsOverride());
              body.push_back(ReturnStmt::Create(m_ctx, loc, called, nullptr));
              break;
            }
            if (last && complete && instead)
            {
              body.push_back(called);
              result = variable(*instead, o.f->getReturnType());
            }
            else if (last && complete && !m_ensures.empty())
            {
              result = local(f, "r", o.f->getReturnType(), called);
              body.push_back(declare(result));
            }
            else
              body.push_back(called);
          }
          if (only_result || (last && complete && !keeps_invariant(cast<CXXMethodDecl>(m_f))))
            continue;
          for (size_t i = 0; i < m_invariants.size(); ++i)
            body.push_back(unless(call(object, const_cast<CXXMethodDecl *>(m_invariants[i]), {}),
                                  static_cast<unsigned>(INVARIANT * (at + 1) + i)));
        }

        std::vector<std::pair<DeclRefExpr *, ValueDecl *>> names;
        std::vector<std::pair<Stmt **, Stmt *>> objects;
        if (!only_result)
        {
          inputs.push_back(result);
          for (size_t i = 0; complete && i < m_ensures.size(); ++i)
          {
            for (const auto &[use, which] : m_ensures[i].uses)
            {
              names.emplace_back(use, use->getDecl());
              use->setDecl(inputs[which]);
            }
            for (Stmt **use : m_this[i])
            {
              objects.emplace_back(use, *use);
              *use = UnaryOperator::Create(m_ctx, name(object), UO_AddrOf, m_ctx.getPointerType(object_type()),
                                           VK_PRValue, OK_Ordinary, loc, false, FPOptionsOverride());
            }
            body.push_back(unless(const_cast<Expr *>(m_ensures[i].expr), static_cast<unsigned>(i + 1)));
          }
          body.push_back(ReturnStmt::Create(m_ctx, loc, number(0), nullptr));
        }
        f->setBody(CompoundStmt::Create(m_ctx, body, FPOptionsOverride(), loc, loc));
        f->setConstexprKind(ConstexprSpecKind::Constexpr);
        Expr *pointer = ImplicitCastExpr::Create(m_ctx, m_ctx.getPointerType(type), CK_FunctionToPointerDecay, name(f),
                                                 nullptr, VK_PRValue, FPOptionsOverride());
        const bool done =
            evaluate(CallExpr::Create(m_ctx, pointer, {}, returns, VK_PRValue, loc, FPOptionsOverride()), value, notes);
        for (auto n = names.rbegin(); n != names.rend(); ++n)
          n->first->setDecl(n->second);
        for (auto n = objects.rbegin(); n != objects.rend(); ++n)
          *n->first = n->second;
        return done;
      }

      auto attempt(const std::vector<Operation> &plan, Failure &why) -> Outcome
      {
        // The conditions of a constructor are in its body, so its initializers run before them.
        std::vector<VarDecl *> inputs;
        const bool knows = !needs_memory(plan.front().f); // Else nothing can be known without the rest.
        for (size_t i = 0; knows && plan.front().f && i < plan.front().args.size(); ++i)
          inputs.push_back(
              variable(plan.front().args[i], plan.front().f->getParamDecl(static_cast<unsigned>(i))->getType()));
        const std::string before = unknown;
        for (const Condition &c : m_accepts[plan.front().f])
          if (knows && !holds(c, inputs).value_or(true)) // Unknown if it is about the object.
            return Outcome::Refused;
        unknown = before;

        m_slow = false;
        APValue value;
        SmallVector<PartialDiagnosticAt> notes;
        if (!evaluate_plan(plan, false, value, notes) || !value.isInt())
          return judge(notes, why);
        const auto code = static_cast<unsigned>(value.getInt().getZExtValue());
        if (code == 0)
          return Outcome::Held;
        if (code >= INVARIANT)
        {
          const SourceLocation at = m_invariants[code % INVARIANT]->getLocation();
          const FunctionDecl *broke = plan[code / INVARIANT - 1].f;
          why = {at, said(at), "", {}};
          if (broke)
            why.notes.push_back(m_unit.note(broke->getLocation(), "after this function"));
          return Outcome::Failed;
        }
        const SourceLocation at = m_ensures[code - 1].stmt->getBeginLoc();
        why = {at, said(at), "", {}};
        const QualType returns = m_f->getReturnType().getNonReferenceType();
        if (returns->isIntegralOrEnumerationType() && evaluate_plan(plan, true, value, notes))
          why.result = Trial::shown(value, returns);
        return Outcome::Failed;
      }

      auto place_of(const Failure &why) const -> std::string
      {
        std::string all = m_unit.position(why.at);
        for (const Note &n : why.notes)
          all += " " + n.file + ":" + std::to_string(n.line);
        return all;
      }

      auto make_simpler(std::vector<Operation> &plan, Failure &why) -> void
      {
        const std::string place = place_of(why);
        const auto accept = [&](std::vector<Operation> other) -> bool {
          Failure again;
          if (attempt(other, again) != Outcome::Failed || place_of(again) != place)
            return false;
          plan = std::move(other);
          why = std::move(again);
          return true;
        };
        for (size_t at = plan.size(); at-- > 1;)
        {
          std::vector<Operation> other = plan;
          other.erase(other.begin() + static_cast<std::ptrdiff_t>(at));
          accept(std::move(other)); // Also without the last one, if something before it is what fails.
        }
        for (size_t at = 0; at < plan.size(); ++at)
          for (size_t p = 0; p < plan[at].args.size(); ++p)
          {
            const std::vector<APValue> &v = values_of(plan[at].f, object_type())[p];
            const QualType type =
                plan[at].f ? plan[at].f->getParamDecl(static_cast<unsigned>(p))->getType().getNonReferenceType()
                           : object_type();
            for (const APValue *value : simplest(v, type))
            {
              std::vector<Operation> other = plan;
              other[at].args[p] = *value;
              if (shown(other) == shown(plan) || accept(std::move(other)))
                break;
            }
          }
      }

      auto report(const std::vector<Operation> &plan, Failure &why) -> void
      {
        m_unit.error(why.at, "runtime",
                     why.text + ", in " + shown(plan) + (why.result.empty() ? "" : ", which returns " + why.result),
                     std::move(why.notes));
      }
    };

    class Finder : public RecursiveASTVisitor<Finder>
    {
  public:
      explicit Finder(Unit &unit) : m_unit(unit)
      {
      }

      using Functions = std::vector<std::pair<FunctionDecl *, std::vector<const Stmt *>>>;

      Functions found;
      Functions with_examples;
      Functions without_goal;

      // Whether a condition calls it, also through others. Then it is there to say what another function does.
      auto is_mentioned(const FunctionDecl *f) -> bool
      {
        for (size_t i = 0; i < m_mentioned.all.size(); ++i) // Which gets longer here.
          if (const FunctionDecl *body = m_mentioned.all[i]->getDefinition(); body && is_ours(m_unit, body))
            m_mentioned.TraverseStmt(body->getBody());
        return m_mentioned.seen.count(f->getCanonicalDecl()) != 0;
      }

      auto shouldVisitTemplateInstantiations() const -> bool
      {
        return true;
      }

      auto TraverseDecl(Decl *d) -> bool
      {
        if (d && !isa<TranslationUnitDecl>(d) && !is_ours(m_unit, d))
          return true;
        return RecursiveASTVisitor::TraverseDecl(d);
      }

      auto VisitFunctionDecl(FunctionDecl *f) -> bool
      {
        const auto *body = f->doesThisDeclarationHaveABody() ? dyn_cast_or_null<CompoundStmt>(f->getBody()) : nullptr;
        if (!body || f->isDependentContext())
          return true;
        std::vector<const Stmt *> specs;
        bool wanted = false;
        bool has_goal = false;
        bool has_example = false;
        for (const Stmt *s : body->body())
        {
          const Spec kind = spec_kind(s);
          if (kind == Spec::None)
            break;
          wanted = wanted || kind == Spec::Requires || kind == Spec::Ensures;
          has_goal = has_goal || kind == Spec::Ensures || kind == Spec::Example;
          has_example = has_example || kind == Spec::Example;
          if (kind != Spec::Proven)
            mention(f, s);
          specs.push_back(s);
        }
        if (has_example)
          with_examples.emplace_back(f, specs);
        if (!has_goal && should_say_more(f, body))
          without_goal.emplace_back(f, specs);
        // Every public function that can change an object has to keep its AU_INVARIANT.
        if (const auto *m = dyn_cast<CXXMethodDecl>(f);
            m && !f->isImplicit() && !f->isDefaulted() && keeps_invariant(m))
          wanted = wanted || !invariants_of(m->getParent()).empty();
        if (wanted)
          found.emplace_back(f, std::move(specs));
        return true;
      }

  private:
      struct Mentioned : RecursiveASTVisitor<Mentioned>
      {
        std::set<const FunctionDecl *> seen;
        std::vector<const FunctionDecl *> all;

        auto VisitCallExpr(CallExpr *e) -> bool
        {
          if (const FunctionDecl *f = e->getDirectCallee(); f && seen.insert(f->getCanonicalDecl()).second)
            all.push_back(f);
          return true;
        }
      };

      auto mention(const FunctionDecl *f, const Stmt *s) -> void
      {
        // The type of the result has to be known, or nothing says which function is called.
        const VarDecl *result = nullptr;
        const Expr *known = spec_kind(s) == Spec::Ensures && !f->getReturnType()->isVoidType()
                                ? spec_condition(m_unit, f, s, result)
                                : nullptr;
        m_mentioned.TraverseStmt(known ? const_cast<Expr *>(known) : const_cast<Stmt *>(s));
      }

      // Loops and decisions.
      struct Decides : RecursiveASTVisitor<Decides>
      {
        bool only_loops = false;
        bool found = false;

        auto VisitStmt(Stmt *s) -> bool
        {
          found = found || isa<ForStmt, WhileStmt, DoStmt, CXXForRangeStmt>(s) ||
                  (!only_loops && isa<IfStmt, SwitchStmt, ConditionalOperator>(s));
          return !found;
        }
      };

      Unit &m_unit;
      Mentioned m_mentioned;

      // A function that works something out, whose name rarely says all of it. In a function that only its own file can
      // call, that takes a loop: small helpers would only make this longer.
      auto should_say_more(const FunctionDecl *f, const CompoundStmt *body) const -> bool
      {
        if (m_unit.profile_of(f) != Profile::Strict || f->isTemplateInstantiation() || f->isMain() || f->isImplicit() ||
            f->isDefaulted() || f->isOverloadedOperator() || f->getReturnType()->isVoidType() || trusted_reason(f) ||
            caller_promise(f) || is_invariant(f))
          return false;
        if (const auto *m = dyn_cast<CXXMethodDecl>(f);
            m && (m->getParent()->isLambda() || isa<CXXConstructorDecl, CXXConversionDecl, CXXDestructorDecl>(m) ||
                  m->getAccess() != AS_public))
          return false;
        Decides decides;
        decides.only_loops = !f->isExternallyVisible();
        decides.TraverseStmt(const_cast<CompoundStmt *>(body));
        return decides.found;
      }
    };
  } // namespace

  namespace
  {
    // How Clang evaluates while this exists.
    class Limits
    {
  public:
      explicit Limits(ASTContext &ctx)
          : m_options(const_cast<LangOptions &>(ctx.getLangOpts())), m_steps(m_options.ConstexprStepLimit),
            m_is_23(m_options.CPlusPlus23)
      {
        m_options.ConstexprStepLimit = STEPS;
        m_options.CPlusPlus23 = true; // From then on, constexpr functions may use any class.
      }

      ~Limits()
      {
        m_options.ConstexprStepLimit = m_steps;
        m_options.CPlusPlus23 = m_is_23;
      }

      Limits(const Limits &) = delete;
      auto operator=(const Limits &) -> Limits & = delete;

  private:
      LangOptions &m_options;
      unsigned m_steps;
      bool m_is_23;
    };
  } // namespace

  auto find_accepted(Unit &unit, const FunctionDecl *f, const std::vector<const Stmt *> &specs)
      -> std::optional<std::vector<APValue>>
  {
    const Limits limits(unit.ctx);
    return Trial(unit, const_cast<FunctionDecl *>(f)).accepted_values(specs);
  }

  auto try_inputs(Unit &unit) -> void
  {
    Finder finder(unit);
    finder.TraverseDecl(unit.ctx.getTranslationUnitDecl());
    const Limits limits(unit.ctx);
    for (const auto &[f, specs] : finder.found)
    {
      std::string name = unit.position(f->getLocation()) + " ";
      llvm::raw_string_ostream(name) << f->getQualifiedNameAsString() << " " << f->getType().getAsString();
      if (!unit.results.tried.emplace(name, Tried()).second)
        continue; // From a header that another file includes too.
      Tried t;
      const auto attempt = [&](auto trial) -> void {
        if (!trial.run(specs, unit.options.inputs))
          t.problem = trial.unknown;
        t.calls = trial.accepted;
      };
      const bool states_promise =
          std::any_of(specs.begin(), specs.end(), [](const Stmt *s) { return spec_kind(s) == Spec::Requires; });
      if (caller_promise(f) && !states_promise)
        t.problem = "it has no AU_REQUIRES for what AU_NEEDS_TRUSTED says";
      else if (f->isVariadic() || f->isMain() || isa<CXXDestructorDecl>(f))
        t.problem = "nothing can call it like this";
      else if (auto *m = dyn_cast<CXXMethodDecl>(f); m && !m->isStatic())
        attempt(MemberTrial(unit, m));
      else
        attempt(Trial(unit, f));
      t.name = f->getQualifiedNameAsString();
      unit.results.tried[name] = std::move(t);
    }

    for (const auto &[f, specs] : finder.with_examples)
    {
      std::string name = unit.position(f->getLocation()) + " example of ";
      llvm::raw_string_ostream(name) << f->getQualifiedNameAsString() << " " << f->getType().getAsString();
      if (!unit.results.tried.emplace(name, Tried()).second)
        continue;
      Tried t;
      t.name = f->getQualifiedNameAsString();
      Trial trial(unit, f);
      if (!trial.check_examples(specs))
        t.problem = "its AU_EXAMPLE: " + trial.unknown;
      t.examples = trial.examples;
      unit.results.tried[name] = std::move(t);
    }

    // One warning for each file, because most programs have several of these.
    std::map<FileID, std::vector<const FunctionDecl *>> silent;
    const auto &sm = unit.ctx.getSourceManager();
    for (const auto &[f, specs] : finder.without_goal)
    {
      if (!unit.options.goals)
        break;
      if (finder.is_mentioned(f))
        continue;
      const auto can_be_tried = [&](auto trial) -> bool {
        trial.quiet = true;
        return trial.run(specs, 4);
      };
      if (auto *m = dyn_cast<CXXMethodDecl>(f);
          m && !m->isStatic() ? can_be_tried(MemberTrial(unit, m)) : can_be_tried(Trial(unit, f)))
        silent[sm.getFileID(sm.getExpansionLoc(f->getLocation()))].push_back(f);
    }
    for (const auto &[file, all] : silent)
    {
      std::string names;
      for (size_t i = 0; i < std::min<size_t>(all.size(), 6); ++i)
        names += (i == 0 ? "" : ", ") + all[i]->getNameAsString() + " (line " +
                 std::to_string(sm.getExpansionLineNumber(all[i]->getLocation())) + ")";
      if (all.size() > 6)
        names += " and " + std::to_string(all.size() - 6) + " more";
      unit.warning(all.front()->getLocation(), "missing-goal",
                   (all.size() == 1 ? "nothing says what this function should do: "
                                    : "nothing says what these functions should do: ") +
                       names + ". Give each an AU_ENSURES or an AU_EXAMPLE from the task");
    }
  }

  auto tried_summary(const Results &results) -> std::string
  {
    size_t calls = 0;
    size_t functions = 0;
    size_t examples = 0;
    std::vector<std::string> not_tried;
    for (const auto &[place, t] : results.tried)
    {
      examples += t.examples;
      if (t.examples != 0 && t.problem.empty())
        continue;
      if (t.problem.empty())
      {
        ++functions;
        calls += t.calls;
      }
      else
        not_tried.push_back(t.name + " (" + t.problem + ")");
    }
    if (results.tried.empty())
      return "";
    std::string out = "generated inputs: " + std::to_string(functions) + (functions == 1 ? " function" : " functions") +
                      " with conditions tried, " + std::to_string(calls) + (calls == 1 ? " call" : " calls");
    if (examples != 0)
      out += ", " + std::to_string(examples) + (examples == 1 ? " example" : " examples");
    if (!not_tried.empty())
    {
      out += ". Not tried: ";
      for (size_t i = 0; i < std::min<size_t>(not_tried.size(), 5); ++i)
        out += (i == 0 ? "" : ", ") + not_tried[i];
      if (not_tried.size() > 5)
        out += " and " + std::to_string(not_tried.size() - 5) + " more";
    }
    return out;
  }
} // namespace av
