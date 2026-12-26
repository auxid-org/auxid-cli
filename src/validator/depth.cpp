// auxid-validator: finds functions that call themselves without a limit.
//
// Copyright (C) 2026 I-A-S (ias@iasoft.dev)
// Copyright (C) 2026 IASoft (PVT) LTD (contact@iasoft.dev)
//
// SPDX-License-Identifier: Apache-2.0 OR MIT
// This source code is licensed under the Apache License, Version 2.0, or the MIT License, at your option.
// Copies of both licenses are in the LICENSE-APACHE and LICENSE-MIT files at the root of this project.

// A function that calls itself once for each part of its input uses up the stack if the input is long, and the program
// crashes. How deep it really gets cannot be known here, so this looks for signs of a limit, and only warns. A call on
// the way around has to pass on a counter that something compares with a constant that the stack has room for, or a
// part of the problem such as its half. Calls into other files and through pointers are not followed.

#include "common.hpp"

#include <clang/AST/RecursiveASTVisitor.h>

#include <deque>

using namespace clang;

namespace av
{
  namespace
  {
    // A limit below this is the end of the recursion, as in `if (n < 2)`.
    constexpr int64_t LEAST_LIMIT = 3;
    // What each call may need. A limit that leaves less is none, because the program crashes before it gets there. An
    // agent chose 50000 for an interpreter, and 1+1+1+... ended it.
    constexpr uint64_t CALL_BYTES = 800;
    constexpr int64_t NO_LIMIT = 100000000;

    auto most_limit() -> int64_t
    {
      return g_stack_size == USUAL_STACK ? 10000 : static_cast<int64_t>(g_stack_size / CALL_BYTES);
    }

    auto stack_text() -> std::string
    {
      if (g_stack_size == USUAL_STACK)
        return "The usual stack of 8 MB";
      return "A stack of " + (g_stack_size % 1024 == 0 ? std::to_string(g_stack_size / 1024) + " KB"
                                                       : std::to_string(g_stack_size) + " bytes");
    }

    struct Call
    {
      const FunctionDecl *to = nullptr;
      SourceLocation at;
      std::vector<const Expr *> args;
      bool trusted = false;
    };

    // An `if` that compares with a limit and goes on either way. It only ends the recursion if it is around it.
    struct Choice
    {
      const ValueDecl *compared = nullptr;
      const IfStmt *at = nullptr;
    };

    // A comparison with a member or parameter, where the names say that it is about how deep this is.
    struct NamedLimit
    {
      const ValueDecl *compared = nullptr;
      const ValueDecl *limit = nullptr;
    };

    struct Function
    {
      std::vector<NamedLimit> named;
      std::vector<Call> calls;
      std::vector<Choice> choices;
      std::set<const ValueDecl *> compared;         // Parameters and members that are compared with a limit,
      std::map<const ValueDecl *, int64_t> too_far; // with one that is too high,
      std::set<const ValueDecl *> counted;          // and those that are counted up or down.
    };

    // Whether nothing after this statement runs.
    auto leaves(const Stmt *s) -> bool
    {
      if (!s)
        return false;
      if (const auto *a = dyn_cast<AttributedStmt>(s))
        return leaves(a->getSubStmt());
      if (const auto *c = dyn_cast<CompoundStmt>(s))
        return llvm::any_of(c->body(), leaves);
      if (const auto *i = dyn_cast<IfStmt>(s))
        return leaves(i->getThen()) && leaves(i->getElse());
      if (const auto *e = dyn_cast<Expr>(s))
      {
        e = e->IgnoreParenImpCasts();
        if (const auto *clean = dyn_cast<ExprWithCleanups>(e))
          e = clean->getSubExpr()->IgnoreParenImpCasts();
        const auto *c = dyn_cast<CallExpr>(e);
        return isa<CXXThrowExpr>(e) || (c && c->getDirectCallee() && c->getDirectCallee()->isNoReturn());
      }
      return isa<ReturnStmt, BreakStmt, ContinueStmt, GotoStmt>(s);
    }

    class Reader : public RecursiveASTVisitor<Reader>
    {
  public:
      Reader(Unit &unit, Function &function) : m_unit(unit), m_function(function)
      {
      }

      // The example of a function calls it, but not while it runs.
      auto TraverseCallExpr(CallExpr *e) -> bool
      {
        return spec_kind(e) == Spec::Example || RecursiveASTVisitor::TraverseCallExpr(e);
      }

      auto TraverseAttributedStmt(AttributedStmt *s) -> bool
      {
        const bool was = m_trusted;
        m_trusted = m_trusted || reason_in(s->getAttrs(), m_unit.ctx.getSourceManager());
        const bool go_on = RecursiveASTVisitor::TraverseAttributedStmt(s);
        m_trusted = was;
        return go_on;
      }

      auto TraverseIfStmt(IfStmt *s) -> bool
      {
        const IfStmt *was = std::exchange(m_choice, leaves(s->getThen()) || leaves(s->getElse()) ? nullptr : s);
        TraverseStmt(s->getCond());
        m_choice = was;
        TraverseStmt(s->getInit());
        if (VarDecl *v = s->getConditionVariable())
          TraverseDecl(v);
        TraverseStmt(s->getThen());
        TraverseStmt(s->getElse());
        return true;
      }

      auto VisitCallExpr(CallExpr *e) -> bool
      {
        const FunctionDecl *f = e->getDirectCallee();
        if (!f)
          return true;
        Call call{f->getCanonicalDecl(), e->getExprLoc(), {e->arg_begin(), e->arg_end()}, m_trusted};
        // The first argument of an operator is its object.
        if (const auto *m = dyn_cast<CXXMethodDecl>(f);
            m && isa<CXXOperatorCallExpr>(e) && !m->isExplicitObjectMemberFunction() && !call.args.empty())
          call.args.erase(call.args.begin());
        m_function.calls.push_back(std::move(call));
        return true;
      }

      auto VisitCXXConstructExpr(CXXConstructExpr *e) -> bool
      {
        m_function.calls.push_back(
            {e->getConstructor()->getCanonicalDecl(), e->getExprLoc(), {e->arg_begin(), e->arg_end()}, m_trusted});
        return true;
      }

      auto VisitBinaryOperator(BinaryOperator *e) -> bool
      {
        if (e->isComparisonOp())
        {
          compare(e->getLHS(), e->getRHS());
          compare(e->getRHS(), e->getLHS());
        }
        else if (e->getOpcode() == BO_AddAssign || e->getOpcode() == BO_SubAssign)
          count(e->getLHS());
        return true;
      }

      auto VisitUnaryOperator(UnaryOperator *e) -> bool
      {
        if (e->isIncrementDecrementOp())
          count(e->getSubExpr());
        return true;
      }

  private:
      Unit &m_unit;
      Function &m_function;
      bool m_trusted = false;
      const IfStmt *m_choice = nullptr; // The one whose condition is being read, if it goes on either way.

      auto count(const Expr *e) -> void;
      auto compare(const Expr *e, const Expr *with) -> void;
    };

    // The parameter or member that a number comes from, and whether something was added to it or taken away.
    auto origin(const Expr *e, bool &changed) -> const ValueDecl *
    {
      for (int steps = 0; e && steps < 16; ++steps)
      {
        e = e->IgnoreParenImpCasts();
        if (const auto *c = dyn_cast<ExplicitCastExpr>(e))
          e = c->getSubExpr();
        else if (const auto *u = dyn_cast<UnaryOperator>(e); u && u->isIncrementDecrementOp())
        {
          changed = true;
          e = u->getSubExpr();
        }
        else if (const auto *b = dyn_cast<BinaryOperator>(e); b && (b->isAdditiveOp() || b->isAssignmentOp()))
        {
          changed = true;
          e = isa<IntegerLiteral>(b->getLHS()->IgnoreParenImpCasts()) ? b->getRHS() : b->getLHS();
        }
        else if (const auto *m = dyn_cast<MemberExpr>(e))
          return m->getType()->isIntegerType() ? dyn_cast<FieldDecl>(m->getMemberDecl()) : nullptr;
        else if (const auto *r = dyn_cast<DeclRefExpr>(e))
        {
          if (!r->getType()->isIntegerType())
            return nullptr;
          if (const auto *p = dyn_cast<ParmVarDecl>(r->getDecl()))
            return p;
          const auto *v = dyn_cast<VarDecl>(r->getDecl());
          e = v && v->isLocalVarDecl() ? v->getInit() : nullptr;
        }
        else
          return nullptr;
      }
      return nullptr;
    }

    // Whether this is a member of something that is still there after the call. A copy of it does not count calls.
    auto stays(const Expr *e) -> bool
    {
      const auto *m = dyn_cast<MemberExpr>(e->IgnoreParenImpCasts());
      if (!m)
      {
        const auto *r = dyn_cast<DeclRefExpr>(e->IgnoreParenImpCasts());
        return r && r->getDecl()->getType()->isReferenceType();
      }
      const Expr *base = m->getBase()->IgnoreParenImpCasts();
      while (const auto *outer = dyn_cast<MemberExpr>(base))
        base = outer->getBase()->IgnoreParenImpCasts();
      const auto *r = dyn_cast<DeclRefExpr>(base);
      const auto *v = r ? dyn_cast<VarDecl>(r->getDecl()) : nullptr;
      return !v || !v->hasLocalStorage() || v->getType()->isReferenceType() || v->getType()->isPointerType();
    }

    auto Reader::count(const Expr *e) -> void
    {
      bool changed = false;
      if (const ValueDecl *d = origin(e, changed); d && (!isa<FieldDecl>(d) || stays(e)))
        m_function.counted.insert(d);
    }

    auto says_depth(const ValueDecl *d) -> bool
    {
      const std::string name = d->getIdentifier() ? d->getName().lower() : "";
      return llvm::any_of(std::initializer_list<const char *>{"depth", "deep", "nest", "recurs"},
                          [&](const char *word) { return name.find(word) != std::string::npos; });
    }

    auto Reader::compare(const Expr *e, const Expr *with) -> void
    {
      // Such as `if (deep >= m_deepest)`. The value is not known, but nobody calls the length of the input that. For a
      // stack of a given size, the value matters too much.
      bool added = false;
      bool limit_changed = false;
      const ValueDecl *counter = origin(e, added);
      const ValueDecl *most = origin(with, limit_changed);
      if (counter && most && counter != most && !limit_changed && !m_choice && g_stack_size == USUAL_STACK &&
          says_depth(counter) && says_depth(most))
        m_function.named.push_back({counter, most});

      Expr::EvalResult limit;
      if (with->isValueDependent() || !with->getType()->isIntegralOrEnumerationType() ||
          !with->EvaluateAsInt(limit, m_unit.ctx))
        return;
      const llvm::APSInt &n = limit.Val.getInt();
      bool changed = false;
      if (n < LEAST_LIMIT || n > NO_LIMIT)
        return;
      if (const ValueDecl *d = origin(e, changed); d && n <= most_limit())
      {
        if (m_choice)
          m_function.choices.push_back({d, m_choice});
        else
          m_function.compared.insert(d);
      }
      else if (d)
        m_function.too_far.emplace(d, n.getExtValue());
    }

    // Whether this is a fraction of something, such as its half, or the place of a child in an array that is a tree.
    auto is_fraction(const Expr *e, const ASTContext &ctx, int steps = 0) -> bool
    {
      if (!e || steps > 8)
        return false;
      e = e->IgnoreParenImpCasts();
      if (const auto *c = dyn_cast<ExplicitCastExpr>(e))
        return is_fraction(c->getSubExpr(), ctx, steps + 1);
      if (const auto *b = dyn_cast<BinaryOperator>(e))
      {
        const BinaryOperatorKind op = b->getOpcode();
        if (op == BO_Rem)
          return true;
        Expr::EvalResult by;
        if ((op == BO_Div || op == BO_Mul || op == BO_Shr || op == BO_Shl) && b->getType()->isIntegerType())
          for (const Expr *side : {b->getLHS(), b->getRHS()})
            if (side->EvaluateAsInt(by, ctx) && by.Val.getInt() >= (b->isShiftOp() ? 1 : 2))
              return true;
        return is_fraction(b->getLHS(), ctx, steps + 1) || is_fraction(b->getRHS(), ctx, steps + 1);
      }
      if (const auto *r = dyn_cast<DeclRefExpr>(e))
      {
        const auto *v = dyn_cast<VarDecl>(r->getDecl());
        return v && v->isLocalVarDecl() && is_fraction(v->getInit(), ctx, steps + 1);
      }
      if (const auto *c = dyn_cast<CallExpr>(e))
      {
        const FunctionDecl *f = c->getDirectCallee();
        if (!f || !f->getIdentifier())
          return false;
        if (f->getName() == "midpoint")
          return true;
        // A part of a view.
        return (f->getName() == "subspan" || f->getName() == "first" || f->getName() == "last" ||
                f->getName() == "substr") &&
               llvm::any_of(c->arguments(), [&](const Expr *a) { return is_fraction(a, ctx, steps + 1); });
      }
      if (const auto *c = dyn_cast<CXXConstructExpr>(e))
        return c->getNumArgs() == 1 && is_fraction(c->getArg(0), ctx, steps + 1);
      return false;
    }
  } // namespace

  auto read_size(StringRef text) -> std::optional<uint64_t>
  {
    text = text.trim();
    text.consume_back_insensitive("B");
    uint64_t unit = 1;
    if (text.consume_back_insensitive("K"))
      unit = 1024;
    else if (text.consume_back_insensitive("M"))
      unit = 1024 * 1024;
    uint64_t number = 0;
    if (text.trim().getAsInteger(10, number) || number == 0 || number > (uint64_t{1} << 40) / unit)
      return std::nullopt;
    return number * unit;
  }

  auto check_depth(Unit &unit, ArrayRef<const FunctionDecl *> functions) -> void
  {
    std::map<const FunctionDecl *, Function> all;
    std::vector<const FunctionDecl *> order; // As they are written, so that every run says the same.
    for (const FunctionDecl *f : functions)
      if (f->hasBody() && !f->isConsteval() && !trusted_reason(f) && all.count(f->getCanonicalDecl()) == 0)
      {
        order.push_back(f->getCanonicalDecl());
        Reader(unit, all[order.back()]).TraverseStmt(f->getBody());
        if (const auto *c = dyn_cast<CXXConstructorDecl>(f->getDefinition()))
          for (const CXXCtorInitializer *i : c->inits())
            Reader(unit, all[order.back()]).TraverseStmt(i->getInit());
      }

    // A call to a virtual function can reach every function that overrides it.
    std::map<const FunctionDecl *, std::set<const FunctionDecl *>> overriders;
    for (const FunctionDecl *f : order)
      if (const auto *m = dyn_cast<CXXMethodDecl>(f))
      {
        std::vector<const CXXMethodDecl *> open(m->begin_overridden_methods(), m->end_overridden_methods());
        while (!open.empty())
        {
          const CXXMethodDecl *base = open.back();
          open.pop_back();
          overriders[base->getCanonicalDecl()].insert(f);
          open.insert(open.end(), base->begin_overridden_methods(), base->end_overridden_methods());
        }
      }

    const auto reaches = [&](const FunctionDecl *from, const FunctionDecl *to) {
      std::set<const FunctionDecl *> seen = {from};
      std::vector<const FunctionDecl *> open = {from};
      while (!open.empty())
      {
        const auto f = all.find(open.back());
        open.pop_back();
        if (f == all.end())
          continue;
        for (const Call &c : f->second.calls)
          if (c.to == to)
            return true;
          else if (seen.insert(c.to).second)
            open.push_back(c.to);
      }
      return false;
    };

    for (auto &[owner, f] : all)
      for (const Choice &c : f.choices)
      {
        Function inside;
        Reader(unit, inside).TraverseStmt(const_cast<Stmt *>(c.at->getThen()));
        Reader(unit, inside).TraverseStmt(const_cast<Stmt *>(c.at->getElse()));
        if (llvm::any_of(inside.calls, [&](const Call &call) { return call.to == owner || reaches(call.to, owner); }))
          f.compared.insert(c.compared);
      }

    // A limit that the function changes itself, or passes on changed, is none.
    const auto changes = [](const Function &f, const ValueDecl *limit) {
      return f.counted.count(limit) != 0 || llvm::any_of(f.calls, [&](const Call &c) {
               return llvm::any_of(c.args, [&](const Expr *arg) {
                 bool changed = false;
                 return origin(arg, changed) == limit && changed;
               });
             });
    };
    for (auto &[owner, f] : all)
      for (const NamedLimit &n : f.named)
        if (!changes(f, n.limit))
          f.compared.insert(n.compared);

    // What is compared with a limit further on counts here too.
    std::map<const ValueDecl *, std::set<const FunctionDecl *>> limited; // And where.
    for (const auto &[owner, f] : all)
      for (const ValueDecl *d : f.compared)
        limited[d].insert(owner);
    for (bool more = true; more;)
    {
      more = false;
      for (const auto &[owner, f] : all)
        for (const Call &c : f.calls)
          if (const auto to = all.find(c.to); to != all.end())
            for (unsigned i = 0; i < std::min<size_t>(c.args.size(), c.to->getNumParams()); ++i)
            {
              const FunctionDecl *body = c.to->getDefinition();
              bool changed = false;
              const ValueDecl *from = origin(c.args[i], changed);
              if (from && body && limited.count(body->getParamDecl(i)) != 0 && limited[from].insert(owner).second)
                more = true;
            }
    }

    const auto has_limit = [&](const FunctionDecl *in, const Call &c) {
      const Function &f = all[in];
      const auto counts_to_limit = [&](const Function &x) {
        // Other functions can compare the same member for their own reasons.
        return llvm::any_of(x.counted, [&](const ValueDecl *d) {
          const auto where = isa<FieldDecl>(d) ? limited.find(d) : limited.end();
          return where != limited.end() &&
                 llvm::any_of(where->second, [&](const FunctionDecl *by) { return by == in || reaches(in, by); });
        });
      };
      if (c.trusted || counts_to_limit(f))
        return true;
      const FunctionDecl *body = c.to->getDefinition();
      for (unsigned i = 0; i < c.args.size(); ++i)
      {
        if (is_fraction(c.args[i], unit.ctx))
          return true;
        bool changed = false;
        const ValueDecl *from = origin(c.args[i], changed);
        const bool ends = from && (limited.count(from) != 0 ||
                                   (body && i < body->getNumParams() && limited.count(body->getParamDecl(i)) != 0));
        if (ends && (changed || f.counted.count(from) != 0))
          return true;
      }
      // Something that counts for this function, such as a guard that is made at its start. One that calls this
      // function again only counts its own calls, and there can be a way around without it.
      return llvm::any_of(f.calls, [&](const Call &other) {
        const auto helper = all.find(other.to);
        return helper != all.end() && other.to != c.to && counts_to_limit(helper->second) && !reaches(other.to, in);
      });
    };

    struct Step
    {
      const FunctionDecl *to;
      SourceLocation at;
    };

    std::map<const FunctionDecl *, std::vector<Step>> steps; // Only the calls without a limit.
    for (const FunctionDecl *f : order)
      for (const Call &c : all[f].calls)
      {
        std::set<const FunctionDecl *> to = {c.to};
        if (const auto it = overriders.find(c.to); it != overriders.end())
          to.insert(it->second.begin(), it->second.end());
        for (const FunctionDecl *t : order)
          if (to.count(t) != 0 && !has_limit(f, c))
            steps[f].push_back({t, c.at});
      }

    // The shortest way from each function back to itself.
    std::set<const FunctionDecl *> reported;
    for (const FunctionDecl *start : order)
    {
      std::map<const FunctionDecl *, const FunctionDecl *> before;
      std::deque<const FunctionDecl *> open = {start};
      while (!open.empty() && before.count(start) == 0)
      {
        const FunctionDecl *f = open.front();
        open.pop_front();
        for (const Step &s : steps[f])
          if (before.emplace(s.to, f).second)
            open.push_back(s.to);
      }
      if (before.count(start) == 0)
        continue;
      std::vector<const FunctionDecl *> way = {start};
      for (const FunctionDecl *f = before[start]; f != start; f = before[f])
        way.push_back(f);
      const bool known = llvm::any_of(way, [&](const FunctionDecl *f) { return reported.count(f) != 0; });
      reported.insert(way.begin(), way.end());
      if (known)
        continue;
      std::string through;
      for (size_t i = way.size(); i-- > 1;)
        through += (through.empty() ? " through '" : i == 1 ? " and '" : ", '") + way[i]->getNameAsString() + "'";
      const FunctionDecl *next = way.size() == 1 ? start : way.back();
      const auto at = llvm::find_if(steps[start], [&](const Step &s) { return s.to == next; });
      const std::string what = "'" + start->getNameAsString() + "' calls itself" + through;
      int64_t high = 0;
      for (const FunctionDecl *f : way)
        for (const auto &[d, n] : all[f].too_far)
        {
          // Only of what counts the calls, and not of any other number.
          bool counts = all[f].counted.count(d) != 0;
          for (const FunctionDecl *from : way)
            for (const Call &c : all[from].calls)
              for (unsigned i = 0; i < c.args.size(); ++i)
              {
                bool changed = false;
                const ValueDecl *passed = origin(c.args[i], changed);
                const FunctionDecl *body = c.to->getDefinition();
                counts = counts ||
                         (changed && (passed == d || (body && i < body->getNumParams() && body->getParamDecl(i) == d)));
              }
          if (counts)
            high = std::max(high, n);
        }
      if (high != 0)
        unit.warning(at->at, "recursion",
                     what + ", and a limit of " + std::to_string(high) + " is too high. " + stack_text() + " has " +
                         std::to_string(g_stack_size / static_cast<uint64_t>(high)) +
                         " bytes for each of so many calls, and the program crashes before it gets there");
      else
        unit.warning(at->at, "recursion",
                     what + ", and nothing shows a limit. If the depth depends on the input, a long input uses up the "
                            "stack and the program crashes");
    }
  }
} // namespace av
