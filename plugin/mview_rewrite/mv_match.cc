/* Copyright (c) 2026, Justin Swanhart and contributors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

/**
  @file plugin/mview_rewrite/mv_match.cc

  View matching (section 3 of the paper) and the rewritten statement.

  A candidate is a view and a mapping of its table instances: each is
  mapped to a distinct instance of the query of the same base table, or is
  an extra table of the view that must be joined through cardinality
  preserving joins.  The query instances that are mapped (S) are replaced
  by the view; the others stay in the FROM clause (a partial substitute,
  the view-matching rule applied to the subexpression over S).

  Columns of the instances of the view, and of the query instances in S
  (through the mapping), share one numbering: the view space.  The
  equivalence classes of the view and of the query (the conjuncts of the
  query over S only) are union-find structures over it.
*/

#include "mview_rewrite.h"
#include <algorithm>
#include <functional>
#include "item_func.h"
#include "item_sum.h"
#include "sql_acl.h"
#include "sql_parse.h"

namespace mv_rewrite {

namespace {

/** The alias of the view when its name is the alias of a table that
    stays in the rewritten statement. */
const char *const FALLBACK_ALIAS= "mv$view";

std::string lower(const std::string &s)
{
  std::string r= s;
  for (char &c : r)
    if (c >= 'A' && c <= 'Z') c= c - 'A' + 'a';
  return r;
}

bool same_ci(const std::string &a, const std::string &b)
{
  return Lex_ident_column(a.data(), a.size()).
           streq(LEX_CSTRING{b.data(), b.size()});
}

/** Union-find over column numbers that grows on demand. */
class Classes
{
public:
  int find(int x)
  {
    grow(x);
    while (m_parent[x] != x)
    {
      m_parent[x]= m_parent[m_parent[x]];
      x= m_parent[x];
    }
    return x;
  }
  void merge(int a, int b)
  {
    a= find(a);
    b= find(b);
    if (a != b) m_parent[std::max(a, b)]= std::min(a, b);
  }
  bool same(int a, int b) { return find(a) == find(b); }

private:
  void grow(int x)
  {
    while (static_cast<int>(m_parent.size()) <= x)
      m_parent.push_back(static_cast<int>(m_parent.size()));
  }
  std::vector<int> m_parent;
};

struct Bound
{
  const Literal *lit{nullptr};
  bool inclusive{true};
  bool set() const { return lit != nullptr; }
};

struct Range
{
  Bound lo, hi;
  const Column_info *column{nullptr};
};

/** A classified conjunct. */
struct Pred
{
  enum Kind { EQ, RANGE, RESIDUAL };
  Kind kind{RESIDUAL};
  int a{-1}, b{-1};  ///< EQ: columns; RANGE: a
  Bound lo, hi;      ///< RANGE
  const Column_info *column{nullptr};
  const Expr *expr{nullptr};
};

/** The comparison of two bounds of the same side. */
int compare_bounds(const Bound &a, const Bound &b, const Column_info &column,
                   bool lower, bool *ok)
{
  int r= 0;
  if (!compare_literals(*a.lit, *b.lit, column, &r))
  {
    *ok= false;
    return 0;
  }
  *ok= true;
  if (r != 0) return r;
  if (a.inclusive == b.inclusive) return 0;
  /* the exclusive bound is the tighter one */
  if (lower) return a.inclusive ? -1 : 1;
  return a.inclusive ? 1 : -1;
}

/** Tighten a range with a bound; false if the literals do not compare. */
bool tighten(Range *range, const Bound &bound, bool lower)
{
  Bound &cur= lower ? range->lo : range->hi;
  if (!cur.set())
  {
    cur= bound;
    return true;
  }
  bool ok;
  const int r= compare_bounds(bound, cur, *range->column, lower, &ok);
  if (!ok) return false;
  /* lower: larger is tighter; upper: smaller is tighter */
  if ((lower && r > 0) || (!lower && r < 0)) cur= bound;
  return true;
}

/** Is the range a contained in the range b (tighter or equal)? */
bool contained(const Range &a, const Range &b, const Column_info &column,
               bool *ok)
{
  *ok= true;
  if (b.lo.set())
  {
    if (!a.lo.set()) return false;
    const int r= compare_bounds(a.lo, b.lo, column, true, ok);
    if (!*ok || r < 0) return false;
  }
  if (b.hi.set())
  {
    if (!a.hi.set()) return false;
    const int r= compare_bounds(a.hi, b.hi, column, false, ok);
    if (!*ok || r > 0) return false;
  }
  return true;
}

/** How the aggregates of a query are taken from an aggregate view. */
enum class Agg_mode
{
  NONE,    ///< a join view, or no aggregation
  EXACT,   ///< the groups of the query are the groups of the view
  ROLLUP,  ///< the groups of the view are regrouped
  DISTINCT ///< SELECT DISTINCT over the groups of the view
};

/** A rewrite that was found, and how good it is. */
struct Candidate
{
  std::string sql;
  /// Lexicographic: tables replaced, aggregation done by the view, groups
  /// taken as they are, fewer extra tables, fewer compensations.
  std::vector<long> score;
};

class Statement;

/** Matching of one view with one mapping. */
class Matcher
{
public:
  Matcher(Statement *st, const View &view, std::vector<int> v2q);
  /** @retval true a rewrite was made (candidate is set) */
  bool run(Candidate *candidate);
  /**
    For the registry: the hub of the view (the instances that are left
    when every table that can be is eliminated), whether it filters rows,
    and the signatures of its residual conjuncts.
  */
  bool analyse(std::vector<bool> *in_hub, bool *filters,
               std::vector<std::string> *residuals);
  std::string why;

private:
  bool fail(const std::string &reason)
  {
    if (why.empty()) why= reason;
    return false;
  }
  int col_id(int vinst, const std::string &column);
  const Column_info *column_info(int id) const;
  int query_col(const Expr &e);  ///< view space id of a query column; -1
  bool classify(const Expr &e, bool query, Pred *pred);
  bool match(const Expr &q, const Expr &v);
  bool match_qq(const Expr &a, const Expr &b);
  bool same_value(int a, int b);
  bool determined_by_groups(const Expr &column);
  bool output_usable(size_t output);
  /** The view column for a view space column (through the query or the
      view classes); empty if none.  Its value may be another one that is
      equal, if it is only for a comparison. */
  std::string simple_output(int id, bool view_classes, bool comparison);
  std::string view_column(const std::string &column) const
  {
    return quote(m_alias) + "." + quote(column);
  }
  bool load_tables();
  bool classify_view();
  bool eliminate_extra_tables();
  bool compensate(std::vector<std::string> *where);

  /* Translation of query expressions to SQL over the view. */
  bool translate(const Expr &e, bool in_agg, std::string *out);
  bool translate_where(const Expr &e, std::string *out);
  bool translate_plain(const Expr &e, std::string *out);
  bool translate_group(const Expr &e, std::string *out);
  bool translate_agg(const Expr &e, std::string *out);
  bool translate_kids(const Expr &e, bool in_agg, std::string *out);
  bool group_value(const Expr &e, std::string *out, bool same_group= true);
  bool one_value(size_t output);
  bool is_interchangeable(const Expr &column);
  bool compares_as_group(const Expr &e, const Expr &kid) const;
  bool print_outer(const Expr &e, std::string *out);
  bool uses_view(const Expr &e) const;
  bool decide_mode();
  bool build_sql(const std::vector<std::string> &where, Candidate *c);

  Statement *m_st;
  const Block &m_q;
  const View &m_v;
  std::vector<int> m_v2q;
  std::vector<int> m_q2v;
  /// The alias of the view in the rewritten statement: its name, which
  /// EXPLAIN shows.
  std::string m_alias;
  std::vector<const Table_info *> m_vinfo;
  const Table_info *m_view_table{nullptr};

  std::map<std::pair<int, std::string>, int> m_ids;
  std::vector<std::pair<int, std::string>> m_names;
  Classes m_qc, m_vc;
  std::map<int, std::vector<int>> m_qmembers;  ///< query class -> columns
  std::map<int, std::vector<int>> m_vmembers;

  std::vector<Pred> m_local;     ///< classified conjuncts of the query
  std::vector<bool> m_is_local;  ///< per conjunct of the query
  std::vector<Pred> m_view_preds;
  std::vector<std::pair<int, int>> m_fk_equalities;
  /// Instances that are left after the elimination of extra tables.
  std::vector<bool> m_alive;
  /// The registry asks for the hub: every instance may be eliminated.
  bool m_hub_mode{false};

  std::vector<int> m_out_ok;  ///< -1 unknown, 0 no, 1 yes
  /// view space column -> outputs that are that column
  std::map<int, std::vector<size_t>> m_simple_outputs;

  Agg_mode m_mode{Agg_mode::NONE};
  bool m_grouped_query{false};
  int m_compensations{0};
  bool m_in_having{false};
  bool m_in_select{false};
  int m_nested{0};              ///< Depth in the expression translated now
};

/** The statement being rewritten and what all candidates share. */
class Statement
{
public:
  Statement(THD *thd, const Options &options, Block *block, Catalog *catalog,
            std::vector<std::string> *notes, Counters *counters)
      : thd(thd),
        options(options),
        q(*block),
        catalog(catalog),
        notes(notes),
        counters(counters) {}

  THD *thd;
  const Options &options;
  const Block &q;
  Catalog *catalog;
  std::vector<std::string> *notes;
  Counters *counters;
  bool only_full_group_by{false};
  /// The order of the rows of the block matters.
  bool ordered{true};
  /// The block is a derived table or a common table expression, or its rows
  /// are sent as text.
  bool rounds{true};

  void note(const View &v, const std::string &text)
  {
    if (options.trace)
      notes->push_back("view " + quote(v.db) + "." + quote(v.name) + ": " +
                       text);
  }
};

Matcher::Matcher(Statement *st, const View &view, std::vector<int> v2q)
    : m_st(st), m_q(st->q), m_v(view), m_v2q(std::move(v2q))
{
  m_q2v.assign(m_q.insts.size(), -1);
  for (size_t j= 0; j < m_v2q.size(); j++)
    if (m_v2q[j] >= 0) m_q2v[m_v2q[j]]= static_cast<int>(j);
  /* the aliases of the tables that stay must not be the alias of the view */
  auto taken= [&](const std::string &alias) {
    for (size_t i= 0; i < m_q.insts.size(); i++)
      if (m_q2v[i] < 0 && same_ci(m_q.insts[i].alias, alias)) return true;
    return false;
  };
  if (!taken(m_v.name))
    m_alias= m_v.name;
  else if (!taken(FALLBACK_ALIAS))
    m_alias= FALLBACK_ALIAS;
}

int Matcher::col_id(int vinst, const std::string &column)
{
  const auto key= std::make_pair(vinst, lower(column));
  auto it= m_ids.find(key);
  if (it != m_ids.end()) return it->second;
  const int id= static_cast<int>(m_names.size());
  m_ids.emplace(key, id);
  m_names.emplace_back(vinst, column);
  return id;
}

const Column_info *Matcher::column_info(int id) const
{
  const auto &n= m_names[id];
  const Table_info *info= m_vinfo[n.first];
  const int c= info->find(n.second);
  return c < 0 ? nullptr : &info->columns[c];
}

int Matcher::query_col(const Expr &e)
{
  if (e.kind != Expr::COLUMN || m_q2v[e.inst] < 0) return -1;
  return col_id(m_q2v[e.inst], e.column);
}

/** The literal of an operand, nullptr if it is not one. */
const Literal *literal_of(const Expr &e)
{
  return e.kind == Expr::LITERAL ? &e.lit : nullptr;
}

bool Matcher::classify(const Expr &e, bool query, Pred *pred)
{
  pred->expr= &e;
  pred->kind= Pred::RESIDUAL;
  auto column= [&](const Expr &x) -> int {
    if (x.kind != Expr::COLUMN) return -1;
    return query ? query_col(x) : col_id(x.inst, x.column);
  };
  if (e.kind != Expr::OP) return true;
  const size_t n= e.kids.size();
  const int ft= e.functype;

  if ((ft == Item_func::EQ_FUNC || ft == Item_func::LT_FUNC ||
       ft == Item_func::LE_FUNC || ft == Item_func::GE_FUNC ||
       ft == Item_func::GT_FUNC) &&
      n == 2)
  {
    const int c0= column(*e.kids[0]);
    const int c1= column(*e.kids[1]);
    /* a = a is true for the values that are not NULL */
    if (ft == Item_func::EQ_FUNC && c0 >= 0 && c0 == c1) return true;
    if (ft == Item_func::EQ_FUNC && c0 >= 0 && c1 >= 0)
    {
      const Column_info *i0= column_info(c0);
      const Column_info *i1= column_info(c1);
      if (i0 == nullptr || i1 == nullptr) return false;
      if (equivalence_compatible(*i0, *i1))
      {
        pred->kind= Pred::EQ;
        pred->a= c0;
        pred->b= c1;
      }
      return true;
    }
    int c= c0;
    const Literal *lit= literal_of(*e.kids[1]);
    int op= ft;
    if (c < 0 || lit == nullptr)
    {
      c= c1;
      lit= literal_of(*e.kids[0]);
      /* 5 < x is x > 5 */
      if (ft == Item_func::LT_FUNC) op= Item_func::GT_FUNC;
      if (ft == Item_func::LE_FUNC) op= Item_func::GE_FUNC;
      if (ft == Item_func::GT_FUNC) op= Item_func::LT_FUNC;
      if (ft == Item_func::GE_FUNC) op= Item_func::LE_FUNC;
    }
    if (c < 0 || lit == nullptr) return true;
    const Column_info *info= column_info(c);
    if (info == nullptr) return false;
    if (!literal_fits(*lit, *info)) return true;
    pred->kind= Pred::RANGE;
    pred->a= c;
    pred->column= info;
    if (op == Item_func::EQ_FUNC || op == Item_func::GE_FUNC ||
        op == Item_func::GT_FUNC)
      pred->lo= {lit, op != Item_func::GT_FUNC};
    if (op == Item_func::EQ_FUNC || op == Item_func::LE_FUNC ||
        op == Item_func::LT_FUNC)
      pred->hi= {lit, op != Item_func::LT_FUNC};
    return true;
  }
  if (ft == Item_func::BETWEEN && !e.negated && n == 3)
  {
    const int c= column(*e.kids[0]);
    const Literal *lo= literal_of(*e.kids[1]);
    const Literal *hi= literal_of(*e.kids[2]);
    if (c < 0 || lo == nullptr || hi == nullptr) return true;
    const Column_info *info= column_info(c);
    if (info == nullptr) return false;
    if (!literal_fits(*lo, *info) || !literal_fits(*hi, *info)) return true;
    pred->kind= Pred::RANGE;
    pred->a= c;
    pred->column= info;
    pred->lo= {lo, true};
    pred->hi= {hi, true};
    return true;
  }
  if (ft == Item_func::IN_FUNC && !e.negated && n == 2)
  {
    const int c= column(*e.kids[0]);
    const Literal *lit= literal_of(*e.kids[1]);
    if (c < 0 || lit == nullptr) return true;
    const Column_info *info= column_info(c);
    if (info == nullptr) return false;
    if (!literal_fits(*lit, *info)) return true;
    pred->kind= Pred::RANGE;
    pred->a= c;
    pred->column= info;
    pred->lo= {lit, true};
    pred->hi= {lit, true};
  }
  return true;
}

/** Do two columns have the same value, not only equal ones, in every row
    of the query? */
bool Matcher::same_value(int a, int b)
{
  if (a == b) return true;
  if (!m_qc.same(a, b)) return false;
  const Column_info *ca= column_info(a), *cb= column_info(b);
  return ca && cb && ca->interchangeable(*cb);
}

/** Structural match of a query expression (columns of S) and a view
    expression, with column references compared through the query
    classes. */
bool Matcher::match(const Expr &q, const Expr &v)
{
  if (q.kind != v.kind) return false;
  switch (q.kind) {
    case Expr::COLUMN:
    {
      const int a= query_col(q);
      if (a < 0) return false;
      return same_value(a, col_id(v.inst, v.column));
    }
    case Expr::LITERAL:
      return q.lit.key == v.lit.key;
    case Expr::OP:
    case Expr::AGG:
      if (q.sig != v.sig || q.pieces != v.pieces || q.slots != v.slots ||
          q.kids.size() != v.kids.size())
        return false;
      for (size_t i= 0; i < q.kids.size(); i++)
        if (!match(*q.kids[i], *v.kids[i])) return false;
      return true;
    default:
      return false;
  }
}

/** Match of two query expressions (columns of S through the query
    classes, other columns by identity). */
bool Matcher::match_qq(const Expr &a, const Expr &b)
{
  if (a.kind != b.kind) return false;
  switch (a.kind) {
    case Expr::COLUMN:
    {
      const int ia= query_col(a);
      const int ib= query_col(b);
      if (ia >= 0 && ib >= 0) return same_value(ia, ib);
      if (ia >= 0 || ib >= 0) return false;
      return a.inst == b.inst && same_ci(a.column, b.column);
    }
    case Expr::LITERAL:
      return a.lit.key == b.lit.key;
    case Expr::PARAM:
      return a.param == b.param;
    case Expr::OP:
    case Expr::AGG:
      if (a.sig != b.sig || a.pieces != b.pieces || a.slots != b.slots ||
          a.kids.size() != b.kids.size())
        return false;
      for (size_t i= 0; i < a.kids.size(); i++)
        if (!match_qq(*a.kids[i], *b.kids[i])) return false;
      return true;
    default:
      return false;
  }
}

/**
  Can an output of the view stand for its expression?  Not if a string column
  has another collation than the expression: the comparisons, the groups and
  the order would be others.
*/
bool Matcher::output_usable(size_t output)
{
  if (m_out_ok[output] >= 0) return m_out_ok[output] == 1;
  bool ok= false;
  const int c= m_view_table->find(m_v.outputs[output].column);
  if (c >= 0)
  {
    const Column_info &vc= m_view_table->columns[c];
    const Expr &e= *m_v.block.select[output].expr;
    const Expr *base= e.kind == Expr::AGG && e.kids.size() == 1 ?
                      e.kids[0].get() : &e;
    ok= true;
    if (base->kind == Expr::COLUMN)
    {
      const Column_info *bc= column_info(col_id(base->inst, base->column));
      const bool same_value= e.kind != Expr::AGG ||
                             e.sumfunc == Item_sum::MIN_FUNC ||
                             e.sumfunc == Item_sum::MAX_FUNC;
      ok= bc != nullptr &&
          (vc.tclass != Type_class::STRING || bc->charset == vc.charset) &&
          (!same_value ||
           (bc->zerofill == vc.zerofill && bc->is_bit == vc.is_bit)) &&
          !(e.kind == Expr::AGG && same_value && bc->zerofill);
    }
  }
  m_out_ok[output]= ok ? 1 : 0;
  return ok;
}

std::string Matcher::simple_output(int id, bool view_classes, bool comparison)
{
  Classes &classes= view_classes ? m_vc : m_qc;
  /* the column itself first */
  for (const bool itself : {true, false})
  {
    for (const auto &entry : m_simple_outputs)
    {
      if (itself ? entry.first != id :
                   !(comparison ? classes.same(entry.first, id) :
                                  same_value(entry.first, id)))
        continue;
      for (size_t output : entry.second)
        if (output_usable(output))
          return view_column(m_v.outputs[output].column);
    }
  }
  return "";
}

/**
  Extra tables of the view (section 3.2): build the foreign key join graph
  and delete nodes with no outgoing and exactly one incoming edge.  The
  join conditions of the deleted edges become query equivalences.
*/
bool Matcher::eliminate_extra_tables()
{
  const int n= static_cast<int>(m_v2q.size());
  m_alive.assign(n, true);
  bool any_extra= false;
  for (int q : m_v2q)
    if (q < 0) any_extra= true;
  if (!any_extra) return true;
  if (!m_st->options.use_foreign_keys)
    return m_hub_mode || fail("the view has tables the query does not have");

  /* An instance with a column that is in a range or residual conjunct of
     the view and equal to no other column cannot be eliminated: the query
     would need the same conjunct, on a column of that table (section
     4.2.2). */
  std::set<int> joined;
  for (const Pred &p : m_view_preds)
    if (p.kind == Pred::EQ)
    {
      joined.insert(p.a);
      joined.insert(p.b);
    }
  std::vector<bool> pinned(n, false);
  for (const Expr_ptr &c : m_v.block.conjuncts)
  {
    std::function<void(const Expr &)> walk= [&](const Expr &e) {
      if (e.kind == Expr::COLUMN &&
          joined.count(col_id(e.inst, e.column)) == 0)
        pinned[e.inst]= true;
      for (const Expr_ptr &kid : e.kids) walk(*kid);
    };
    bool is_eq= false;
    for (const Pred &p : m_view_preds)
      if (p.expr == c.get() && p.kind == Pred::EQ) is_eq= true;
    if (!is_eq) walk(*c);
  }

  struct Edge
  {
    int from, to;
    std::vector<std::pair<int, int>> pairs;
  };
  std::vector<Edge> edges;

  /* columns the query rejects NULL for: in a range or equal to another */
  auto null_rejected= [&](int id) {
    for (const Pred &p : m_local)
    {
      if (p.kind == Pred::RANGE && m_qc.same(p.a, id)) return true;
      if (p.kind == Pred::EQ && (m_qc.same(p.a, id) || m_qc.same(p.b, id)))
        return true;
    }
    return false;
  };

  for (int i= 0; i < n; i++)
  {
    const Table_info *from= m_vinfo[i];
    for (const Table_info::Foreign_key &fk : from->foreign_keys)
    {
      for (int j= 0; j < n; j++)
      {
        if (j == i) continue;
        const Table_info *to= m_vinfo[j];
        if (fk.ref_db != to->db || fk.ref_table != to->name) continue;
        /* the referenced columns are a unique key */
        bool unique= false;
        for (const auto &key : to->unique_keys)
        {
          if (key.size() != fk.ref_columns.size()) continue;
          bool all= true;
          for (const std::string &k : key)
          {
            bool found= false;
            for (const std::string &r : fk.ref_columns)
              if (same_ci(k, r)) found= true;
            if (!found) all= false;
          }
          if (all) unique= true;
        }
        if (!unique) continue;
        Edge edge{i, j, {}};
        bool ok= true;
        for (size_t k= 0; k < fk.columns.size() && ok; k++)
        {
          const int f= from->find(fk.columns[k]);
          const int c= to->find(fk.ref_columns[k]);
          if (f < 0 || c < 0)
          {
            ok= false;
            break;
          }
          const int fid= col_id(i, from->columns[f].name);
          const int cid= col_id(j, to->columns[c].name);
          /* the view joins them (directly or transitively) */
          if (!m_vc.same(fid, cid)) ok= false;
          /* every row has a non-NULL foreign key, or the query does not
             want the rows with a NULL */
          if (from->columns[f].nullable &&
              !(m_v2q[i] >= 0 && null_rejected(fid)))
            ok= false;
          edge.pairs.emplace_back(fid, cid);
        }
        if (ok) edges.push_back(std::move(edge));
      }
    }
  }

  std::vector<bool> &alive= m_alive;
  bool progress= true;
  while (progress)
  {
    progress= false;
    for (int j= 0; j < n; j++)
    {
      if (!alive[j] || m_v2q[j] >= 0 || pinned[j]) continue;
      int outgoing= 0, incoming= 0;
      const Edge *in= nullptr;
      for (const Edge &e : edges)
      {
        if (!alive[e.from] || !alive[e.to]) continue;
        if (e.from == j) outgoing++;
        if (e.to == j)
        {
          incoming++;
          in= &e;
        }
      }
      if (outgoing == 0 && incoming == 1)
      {
        alive[j]= false;
        for (const auto &p : in->pairs) m_fk_equalities.push_back(p);
        progress= true;
      }
    }
  }
  if (m_hub_mode) return true;
  for (int j= 0; j < n; j++)
    if (alive[j] && m_v2q[j] < 0)
      return fail("table " + m_v.block.insts[j].alias +
                  " of the view is not joined by a foreign key to a unique "
                  "key (not NULL)");
  return true;
}

/**
  The subsumption tests (section 3.1.2) and the compensating predicates
  (section 3.1.3).
*/
bool Matcher::compensate(std::vector<std::string> *where)
{
  /* equijoin subsumption: every view class is inside a query class */
  for (const Pred &p : m_view_preds)
  {
    if (p.kind != Pred::EQ) continue;
    if (!m_qc.same(p.a, p.b))
      return fail("the view has a column equality the query does not have");
  }

  /* compensating equalities between the view classes of a query class */
  std::map<int, std::vector<int>> view_classes_of;  // query root -> view roots
  for (int id= 0; id < static_cast<int>(m_names.size()); id++)
  {
    auto &roots= view_classes_of[m_qc.find(id)];
    const int vr= m_vc.find(id);
    if (std::find(roots.begin(), roots.end(), vr) == roots.end())
      roots.push_back(vr);
  }
  for (const auto &entry : view_classes_of)
  {
    if (entry.second.size() < 2) continue;
    std::string first;
    for (int vr : entry.second)
    {
      const std::string col= simple_output(vr, true, true);
      if (col.empty())
        return fail("a column of a compensating equality is not in the view");
      if (first.empty())
      {
        first= col;
      }
      else
      {
        where->push_back("(" + first + " = " + col + ")");
        m_compensations++;
      }
    }
  }

  /* ranges of the query and of the view */
  std::map<int, Range> qranges, vranges;  // by query root / view root
  for (const Pred &p : m_local)
  {
    if (p.kind != Pred::RANGE) continue;
    Range &r= qranges[m_qc.find(p.a)];
    if (r.column == nullptr) r.column= p.column;
    if ((p.lo.set() && !tighten(&r, p.lo, true)) ||
        (p.hi.set() && !tighten(&r, p.hi, false)))
      return fail("ranges of the query cannot be compared");
  }
  for (const Pred &p : m_view_preds)
  {
    if (p.kind != Pred::RANGE) continue;
    Range &r= vranges[m_vc.find(p.a)];
    if (r.column == nullptr) r.column= p.column;
    if ((p.lo.set() && !tighten(&r, p.lo, true)) ||
        (p.hi.set() && !tighten(&r, p.hi, false)))
      return fail("ranges of the view cannot be compared");
  }
  /* range subsumption, and the view range of each query class */
  std::map<int, Range> effective;  // query root -> tightest view range
  for (const auto &entry : vranges)
  {
    const int qroot= m_qc.find(entry.first);
    const Range &vr= entry.second;
    Range qr;
    auto it= qranges.find(qroot);
    if (it != qranges.end()) qr= it->second;
    bool ok;
    if (!contained(qr, vr, *vr.column, &ok) || !ok)
      return fail("a range of the view does not contain the range of the "
                  "query");
    Range &eff= effective[qroot];
    if (eff.column == nullptr) eff.column= vr.column;
    if ((vr.lo.set() && !tighten(&eff, vr.lo, true)) ||
        (vr.hi.set() && !tighten(&eff, vr.hi, false)))
      return fail("ranges of the view cannot be compared");
  }
  /* compensating ranges */
  for (const auto &entry : qranges)
  {
    const Range &qr= entry.second;
    Range eff;
    auto it= effective.find(entry.first);
    if (it != effective.end()) eff= it->second;
    bool need_lo= false, need_hi= false, ok= true;
    if (qr.lo.set())
      need_lo= !eff.lo.set() ||
                compare_bounds(qr.lo, eff.lo, *qr.column, true, &ok) > 0;
    if (!ok) return fail("ranges cannot be compared");
    if (qr.hi.set())
      need_hi= !eff.hi.set() ||
                compare_bounds(qr.hi, eff.hi, *qr.column, false, &ok) < 0;
    if (!ok) return fail("ranges cannot be compared");
    if (!need_lo && !need_hi) continue;
    const std::string col= simple_output(entry.first, false, true);
    if (col.empty())
      return fail("a column of a compensating range is not in the view");
    int r= 1;
    if (need_lo && need_hi && qr.lo.inclusive && qr.hi.inclusive &&
        compare_literals(*qr.lo.lit, *qr.hi.lit, *qr.column, &r) && r == 0)
    {
      where->push_back("(" + col + " = " + qr.lo.lit->text + ")");
      m_compensations++;
      continue;
    }
    if (need_lo)
    {
      where->push_back("(" + col + (qr.lo.inclusive ? " >= " : " > ") +
                       qr.lo.lit->text + ")");
      m_compensations++;
    }
    if (need_hi)
    {
      where->push_back("(" + col + (qr.hi.inclusive ? " <= " : " < ") +
                       qr.hi.lit->text + ")");
      m_compensations++;
    }
  }

  /* residual subsumption, and the residual conjuncts the view lacks */
  std::vector<bool> matched(m_local.size(), false);
  for (const Pred &vp : m_view_preds)
  {
    if (vp.kind != Pred::RESIDUAL) continue;
    bool found= false;
    for (size_t i= 0; i < m_local.size() && !found; i++)
    {
      if (m_local[i].kind != Pred::RESIDUAL) continue;
      if (match(*m_local[i].expr, *vp.expr))
      {
        matched[i]= true;
        found= true;
      }
    }
    if (!found)
      return fail("the view has a condition the query does not have");
  }
  for (size_t i= 0; i < m_local.size(); i++)
  {
    if (m_local[i].kind != Pred::RESIDUAL || matched[i]) continue;
    std::string sql;
    if (!translate_where(*m_local[i].expr, &sql))
      return fail("a compensating condition cannot be computed from the "
                  "view");
    where->push_back("(" + sql + ")");
    m_compensations++;
  }
  return true;
}

bool Matcher::uses_view(const Expr &e) const
{
  if (e.kind == Expr::COLUMN) return m_q2v[e.inst] >= 0;
  for (const Expr_ptr &kid : e.kids)
    if (uses_view(*kid)) return true;
  return false;
}

/** An expression over the tables that stay. */
bool Matcher::print_outer(const Expr &e, std::string *out)
{
  switch (e.kind) {
    case Expr::COLUMN:
      if (m_q2v[e.inst] >= 0) return false;
      *out= quote(m_q.insts[e.inst].alias) + "." + quote(e.column);
      return true;
    case Expr::LITERAL:
      *out= e.lit.text;
      return true;
    case Expr::PARAM:
      *out= param_marker(e.param);
      return true;
    case Expr::OP:
    case Expr::AGG:
    {
      std::string s= e.pieces[0];
      for (size_t i= 0; i < e.slots.size(); i++)
      {
        std::string kid;
        if (!print_outer(*e.kids[e.slots[i]], &kid)) return false;
        s+= operand_sql(*e.kids[e.slots[i]], kid);
        s+= e.pieces[i + 1];
      }
      *out= std::move(s);
      return true;
    }
    default:
      return false;
  }
}

bool Matcher::translate_kids(const Expr &e, bool in_agg, std::string *out)
{
  std::string s= e.pieces[0];
  for (size_t i= 0; i < e.slots.size(); i++)
  {
    std::string kid;
    m_nested++;
    const bool ok= translate(*e.kids[e.slots[i]], in_agg, &kid);
    m_nested--;
    if (!ok) return false;
    s+= operand_sql(*e.kids[e.slots[i]], kid);
    s+= e.pieces[i + 1];
  }
  *out= std::move(s);
  return true;
}

/** A query expression over a join view (and the tables that stay). */
bool Matcher::translate_plain(const Expr &e, std::string *out)
{
  if (!uses_view(e)) return print_outer(e, out);
  if (e.kind != Expr::LITERAL)
  {
    for (size_t i= 0; i < m_v.outputs.size(); i++)
    {
      if (match(e, *m_v.block.select[i].expr) && output_usable(i))
      {
        *out= view_column(m_v.outputs[i].column);
        return true;
      }
    }
  }
  switch (e.kind) {
    case Expr::COLUMN:
      *out= simple_output(query_col(e), false, false);
      return !out->empty();
    case Expr::LITERAL:
      *out= e.lit.text;
      return true;
    case Expr::PARAM:
      *out= param_marker(e.param);
      return true;
    case Expr::OP:
    case Expr::AGG:
    {
      std::string s= e.pieces[0];
      for (size_t i= 0; i < e.slots.size(); i++)
      {
        std::string kid;
        if (!translate_plain(*e.kids[e.slots[i]], &kid)) return false;
        s+= operand_sql(*e.kids[e.slots[i]], kid);
        s+= e.pieces[i + 1];
      }
      *out= std::move(s);
      return true;
    }
    default:
      return false;
  }
}

/** A query expression outside of aggregate functions, over the group
    columns of an aggregate view. */
/**
  Are all the values in a group of the view the same one, not only equal?
  The strings of most collations are not ('a' and 'A', 'a' and 'a '), and the
  view has one of them.
*/
static bool is_one_value(const Column_info &column)
{
  return column.tclass != Type_class::STRING ||
         column.charset == &my_charset_bin ||
         ((column.charset->state & MY_CS_BINSORT) &&
          (column.charset->state & MY_CS_NOPAD));
}

bool Matcher::one_value(size_t output)
{
  const int c= m_view_table->find(m_v.outputs[output].column);
  return c >= 0 && is_one_value(m_view_table->columns[c]);
}

bool Matcher::is_interchangeable(const Expr &column)
{
  const Column_info *c= column_info(query_col(column));
  return c && is_one_value(*c);
}

/** Does an operator give the same result for all the strings that are equal
    to an operand? */
bool Matcher::compares_as_group(const Expr &e, const Expr &kid) const
{
  switch (e.functype) {
  case Item_func::EQ_FUNC:
  case Item_func::EQUAL_FUNC:
  case Item_func::NE_FUNC:
  case Item_func::LT_FUNC:
  case Item_func::LE_FUNC:
  case Item_func::GT_FUNC:
  case Item_func::GE_FUNC:
  case Item_func::BETWEEN:
  case Item_func::IN_FUNC:
  case Item_func::ISNULL_FUNC:
  case Item_func::ISNOTNULL_FUNC:
    break;
  default:
    return false;
  }
  if (kid.kind != Expr::COLUMN) return false;
  const auto charset= [&](const Expr &column)
  {
    const Table_info *info= m_q.insts[column.inst].info;
    const int c= info->find(column.column);
    return c < 0 || info->columns[c].tclass != Type_class::STRING ?
           nullptr : info->columns[c].charset;
  };
  /* The others must not make it a comparison of another collation */
  for (const Expr_ptr &other : e.kids)
  {
    if (other->kind == Expr::PARAM ||
        (other->kind == Expr::LITERAL &&
         (other->lit.kind == Literal::NULL_VALUE ||
          (other->lit.kind == Literal::STRING &&
           other->lit.charset != &my_charset_bin))) ||
        (other->kind == Expr::COLUMN && charset(*other) &&
         charset(*other) == charset(kid)))
      continue;
    return false;
  }
  return true;
}

/**
  An expression over the groups of the view: it must have one value for all
  the rows of a group.

  @param same_group  any of the values that are equal in the group will do
*/
bool Matcher::group_value(const Expr &e, std::string *out, bool same_group)
{
  if (!uses_view(e)) return print_outer(e, out);
  if (e.kind != Expr::LITERAL)
  {
    for (size_t i= 0; i < m_v.outputs.size(); i++)
    {
      if (m_v.outputs[i].kind != View_output::GROUP) continue;
      if (match(e, *m_v.block.select[i].expr) && output_usable(i) &&
          (same_group || one_value(i)))
      {
        *out= view_column(m_v.outputs[i].column);
        return true;
      }
    }
  }
  switch (e.kind) {
    case Expr::COLUMN:
      /* a group of the view, by a column that is equal to this one */
      *out= simple_output(query_col(e), false, false);
      return !out->empty() && (same_group || is_interchangeable(e));
    case Expr::LITERAL:
      *out= e.lit.text;
      return true;
    case Expr::PARAM:
      *out= param_marker(e.param);
      return true;
    case Expr::OP:
    {
      std::string s= e.pieces[0];
      for (size_t i= 0; i < e.slots.size(); i++)
      {
        std::string kid;
        const Expr &k= *e.kids[e.slots[i]];
        if (!group_value(k, &kid, compares_as_group(e, k))) return false;
        s+= operand_sql(*e.kids[e.slots[i]], kid);
        s+= e.pieces[i + 1];
      }
      *out= std::move(s);
      return true;
    }
    default:
      return false;
  }
}

/** An expression of an aggregate view outside of aggregate functions. */
bool Matcher::translate_group(const Expr &e, std::string *out)
{
  if (e.kind == Expr::AGG) return translate_agg(e, out);
  if (e.has_agg)
  {
    if (e.kind != Expr::OP) return false;
    return translate_kids(e, false, out);
  }
  return group_value(e, out);
}

/** An aggregate function from the states or the groups of the view. */
bool Matcher::translate_agg(const Expr &e, std::string *out)
{
  const bool exact= m_mode == Agg_mode::EXACT;
  const Expr *arg= e.kids.size() == 1 ? e.kids[0].get() : nullptr;

  auto state_of= [&](Mview_agg_state::Kind kind) -> int {
    if (arg == nullptr) return -1;
    for (size_t i= 0; i < m_v.outputs.size(); i++)
    {
      const View_output &o= m_v.outputs[i];
      if (o.kind != View_output::STATE || m_v.state_kinds[o.state] != kind)
        continue;
      const Expr &se= *m_v.block.select[i].expr;
      if (se.kids.size() == 1 && match(*arg, *se.kids[0]) &&
          output_usable(i))
        return static_cast<int>(i);
    }
    return -1;
  };
  auto col= [&](int output) { return view_column(m_v.outputs[output].column); };

  if (!e.distinct)
  {
    switch (e.sumfunc) {
      case Item_sum::COUNT_FUNC:
      {
        std::string c;
        if (e.count_star)
        {
          for (size_t i= 0; i < m_v.outputs.size(); i++)
            if (m_v.outputs[i].kind == View_output::COUNT_STAR)
              c= view_column(m_v.outputs[i].column);
        }
        else
        {
          const int s= state_of(Mview_agg_state::COUNT);
          if (s >= 0) c= col(s);
        }
        if (c.empty()) break;
        *out= exact ? c : "CAST(COALESCE(SUM(" + c + "),0) AS SIGNED)";
        return true;
      }
      case Item_sum::SUM_FUNC:
      {
        const int s= state_of(Mview_agg_state::SUM);
        if (s < 0) break;
        *out= exact ? col(s) : "SUM(" + col(s) + ")";
        return true;
      }
      case Item_sum::AVG_FUNC:
      {
        const int s= state_of(Mview_agg_state::SUM);
        if (s < 0) break;
        const int c= m_v.state_count[m_v.outputs[s].state];
        if (c < 0) break;
        *out= exact ? "(" + col(s) + " / NULLIF(" + col(c) + ",0))"
                     : "(SUM(" + col(s) + ") / NULLIF(SUM(" + col(c) + "),0))";
        return true;
      }
      case Item_sum::MIN_FUNC:
      case Item_sum::MAX_FUNC:
      {
        const bool is_min= e.sumfunc == Item_sum::MIN_FUNC;
        const int s=
            state_of(is_min ? Mview_agg_state::MIN : Mview_agg_state::MAX);
        if (s < 0) break;
        *out= exact ? col(s) : (is_min ? "MIN(" : "MAX(") + col(s) + ")";
        return true;
      }
      case Item_sum::STD_FUNC:
      case Item_sum::VARIANCE_FUNC:
      {
        /* from the number of the values, their sum and the sum of their
           squares, as the view computes them (Aggregate_builder in
           sql_mview.cc) */
        const int s= state_of(Mview_agg_state::SUM);
        if (s < 0) break;
        const int c= m_v.state_count[m_v.outputs[s].state];
        if (c < 0) break;
        int q= -1;
        for (size_t i= 0; i < m_v.outputs.size() && q < 0; i++)
        {
          const View_output &o= m_v.outputs[i];
          if (o.kind != View_output::STATE ||
              m_v.state_kinds[o.state] != Mview_agg_state::SUM)
            continue;
          const Expr &se= *m_v.block.select[i].expr;
          if (se.kids.size() != 1) continue;
          const Expr &product= *se.kids[0];
          if (product.kind == Expr::OP &&
              product.pieces.size() == 3 && product.pieces[1] == " * " &&
              product.kids.size() == 2 && match(*arg, *product.kids[0]) &&
              match(*arg, *product.kids[1]) && output_usable(i))
            q= static_cast<int>(i);
        }
        if (q < 0) break;
        const std::string &name= e.pieces.empty() ? std::string() : e.pieces[0];
        const bool sample= name.compare(0, 12, "stddev_samp(") == 0 ||
                            name.compare(0, 9, "var_samp(") == 0;
        auto total= [&](int output) {
          return exact ? col(output) : "SUM(" + col(output) + ")";
        };
        const std::string n= total(c);
        const std::string variance=
            "(CASE WHEN " + n + (sample ? " > 1" : " > 0") + " THEN CAST((" +
            n + " * " + total(q) + ") - (" + total(s) + " * " + total(s) +
            ") AS DOUBLE) / (CAST(" + n + " AS DOUBLE) * " +
            (sample ? "(" + n + " - 1)" : n) + ") END)";
        std::string value=
            e.sumfunc == Item_sum::STD_FUNC ? "SQRT" + variance : variance;
        if (m_in_select)
        {
          /* The function gives a floating point number with a fixed number
             of decimals, which it is rounded to when it is sent as text or
             stored in a table */
          if (m_nested || !m_st->rounds) return false;
          const Column_info &sum= m_view_table->columns[
              m_view_table->find(m_v.outputs[s].column)];
          value= "ROUND(" + value + "," +
                 std::to_string(std::min<ulonglong>(
                     sum.decimals + m_st->thd->variables.div_precincrement,
                     FLOATING_POINT_DECIMALS - 1)) + ")";
        }
        *out= std::move(value);
        return true;
      }
      default:
        break;
    }
  }

  /* a stored aggregate that is recomputed: only as it is */
  if (exact)
  {
    for (size_t i= 0; i < m_v.outputs.size(); i++)
    {
      const View_output &o= m_v.outputs[i];
      if (o.kind != View_output::STATE) continue;
      if (match(e, *m_v.block.select[i].expr) && output_usable(i))
      {
        *out= view_column(o.column);
        return true;
      }
    }
  }

  /* MIN and MAX of ENUM and SET compare their strings, or their numbers when
     there is an index: the view has other ones. Those of ZEROFILL columns
     have the zeros or not with the plan. */
  if (arg != nullptr && arg->kind == Expr::COLUMN && !e.distinct &&
      (e.sumfunc == Item_sum::MIN_FUNC || e.sumfunc == Item_sum::MAX_FUNC))
  {
    const Table_info *info= m_q.insts[arg->inst].info;
    const int c= info->find(arg->column);
    if (c < 0 || info->columns[c].is_enum || info->columns[c].zerofill)
      return false;
  }

  /* aggregates that give the same value over the groups of the view as
     over their rows, of group expressions */
  const bool bit_and_or= e.sumfunc == Item_sum::SUM_BIT_FUNC &&
                          (e.pieces[0].compare(0, 8, "bit_and(") == 0 ||
                           e.pieces[0].compare(0, 7, "bit_or(") == 0);
  const bool idempotent= e.sumfunc == Item_sum::MIN_FUNC ||
                          e.sumfunc == Item_sum::MAX_FUNC || e.distinct ||
                          bit_and_or;
  if (!idempotent) return false;
  if (exact)
  {
    /* the value of the group: MIN and MAX of a group expression */
    if ((e.sumfunc == Item_sum::MIN_FUNC || e.sumfunc == Item_sum::MAX_FUNC) &&
        arg != nullptr && !e.distinct)
      return group_value(*arg, out);
    return false;
  }
  std::string s= e.pieces[0];
  for (size_t i= 0; i < e.slots.size(); i++)
  {
    std::string kid;
    if (!group_value(*e.kids[e.slots[i]], &kid, !bit_and_or)) return false;
    s+= operand_sql(*e.kids[e.slots[i]], kid);
    s+= e.pieces[i + 1];
  }
  *out= std::move(s);
  return true;
}

/**
  Do the GROUP BY expressions of the query determine a column: is there a
  unique key of its table in them?
*/
bool Matcher::determined_by_groups(const Expr &column)
{
  const Table_info *info= m_q.insts[column.inst].info;
  for (const std::vector<std::string> &key : info->unique_keys)
  {
    bool all= true;
    for (const std::string &name : key)
    {
      const int c= info->find(name);
      if (c < 0 || info->columns[c].nullable)
      {
        all= false;
        break;
      }
      const int id= m_q2v[column.inst] >= 0 ?
                    col_id(m_q2v[column.inst], info->columns[c].name) : -1;
      bool found= false;
      for (const Expr_ptr &g : m_q.group)
      {
        if (g->kind != Expr::COLUMN) continue;
        const int gid= query_col(*g);
        if (id >= 0 && gid >= 0 ? m_qc.same(id, gid) :
            g->inst == column.inst && same_ci(g->column, name))
          found= true;
      }
      if (!found)
      {
        all= false;
        break;
      }
    }
    if (all) return true;
  }
  return false;
}

/**
  A query expression as SQL over the view.  In a grouped query, a column
  outside of aggregate functions must be in a GROUP BY expression of the
  query, or depend on them.
*/
bool Matcher::translate(const Expr &e, bool in_agg, std::string *out)
{
  if (m_grouped_query && !in_agg && !e.has_agg &&
      m_mode != Agg_mode::EXACT && e.kind != Expr::LITERAL &&
      e.kind != Expr::PARAM)
  {
    for (const Expr_ptr &g : m_q.group)
    {
      if (match_qq(e, *g))
      {
        /* The server does not see a group in a larger expression */
        if (m_nested && m_st->only_full_group_by && g->kind != Expr::COLUMN)
          return false;
        return m_mode == Agg_mode::NONE ? translate_plain(*g, out)
                                        : group_value(*g, out);
      }
    }
    if (e.kind == Expr::COLUMN)
    {
      if (m_st->only_full_group_by || m_in_having || !determined_by_groups(e))
        return false;
      return m_mode == Agg_mode::NONE ? translate_plain(e, out)
                                      : group_value(e, out);
    }
    if (e.kind == Expr::OP) return translate_kids(e, in_agg, out);
  }
  if (m_mode == Agg_mode::NONE)
  {
    if (e.kind == Expr::AGG)
    {
      if (!uses_view(e)) return print_outer(e, out);
      return translate_kids(e, true, out);
    }
    if (in_agg || !e.has_agg) return translate_plain(e, out);
    if (e.kind != Expr::OP) return false;
    return translate_kids(e, in_agg, out);
  }
  return translate_group(e, out);
}

/** A condition on the rows of the view (WHERE): over its columns, or its
    group columns for an aggregate view. */
bool Matcher::translate_where(const Expr &e, std::string *out)
{
  if (e.has_agg) return false;
  return m_mode == Agg_mode::NONE ? translate_plain(e, out)
                                  : group_value(e, out);
}

/** Exact groups, rollup, or DISTINCT over the groups (section 3.3). */
bool Matcher::decide_mode()
{
  m_grouped_query= m_q.aggregated();
  if (!m_v.is_aggregate)
  {
    m_mode= Agg_mode::NONE;
    return true;
  }
  if (!m_q.aggregated())
  {
    if (!m_q.distinct)
      return fail("an aggregate view for a query without aggregation");
    m_mode= Agg_mode::DISTINCT;
    return true;
  }
  /* the one row of a view without groups is there without rows as well */
  if (!m_q.group.empty())
  {
    bool groups= false;
    for (const View_output &o : m_v.outputs)
      if (o.kind == View_output::GROUP) groups= true;
    if (!groups) return fail("the view has no groups");
  }
  /* every GROUP BY expression of the query is one of the view */
  std::vector<bool> view_group_used(m_v.outputs.size(), false);
  for (const Expr_ptr &g : m_q.group)
  {
    bool found= false;
    for (size_t i= 0; i < m_v.outputs.size(); i++)
    {
      if (m_v.outputs[i].kind != View_output::GROUP) continue;
      if (match(*g, *m_v.block.select[i].expr))
      {
        view_group_used[i]= true;
        found= true;
      }
    }
    if (!found)
    {
      /* it may still be computed from the group columns: regroup */
      std::string dummy;
      if (!group_value(*g, &dummy))
        return fail("a GROUP BY expression of the query is not computed from "
                    "the groups of the view");
      m_mode= Agg_mode::ROLLUP;
    }
  }
  if (m_mode != Agg_mode::ROLLUP)
  {
    bool all= true;
    for (size_t i= 0; i < m_v.outputs.size(); i++)
      if (m_v.outputs[i].kind == View_output::GROUP && !view_group_used[i])
        all= false;
    m_mode= all ? Agg_mode::EXACT : Agg_mode::ROLLUP;
  }
  return true;
}

bool Matcher::build_sql(const std::vector<std::string> &where_in,
                        Candidate *c)
{
  std::vector<std::string> where= where_in;
  std::vector<std::string> having;
  const bool exact= m_mode == Agg_mode::EXACT;

  std::string sql= "SELECT ";
  if (m_q.distinct || m_mode == Agg_mode::DISTINCT) sql+= "DISTINCT ";
  for (size_t i= 0; i < m_q.select.size(); i++)
  {
    std::string s;
    m_in_select= true;
    const bool ok= translate(*m_q.select[i].expr, false, &s);
    m_in_select= false;
    if (!ok)
      return fail("select expression " + std::to_string(i + 1) +
                  " cannot be computed from the view");
    if (i != 0) sql+= ", ";
    sql+= s + " AS " + quote(m_q.select[i].name);
  }
  sql+= " FROM " + quote(m_v.db) + "." + quote(m_v.name) + " " +
         quote(m_alias);
  for (size_t i= 0; i < m_q.insts.size(); i++)
  {
    if (m_q2v[i] >= 0) continue;
    const Instance &in= m_q.insts[i];
    sql+= ", " + quote(in.db) + "." + quote(in.table) + " " + quote(in.alias);
  }
  for (size_t i= 0; i < m_q.conjuncts.size(); i++)
  {
    if (m_is_local[i]) continue;
    std::string s;
    if (!translate_where(*m_q.conjuncts[i], &s))
      return fail("a join condition cannot be computed from the view");
    where.push_back("(" + s + ")");
  }
  for (const Expr_ptr &h : m_q.having)
  {
    std::string s;
    m_in_having= !exact;
    const bool ok= translate(*h, false, &s);
    m_in_having= false;
    if (!ok)
      return fail("a HAVING condition cannot be computed from the view");
    (exact ? where : having).push_back("(" + s + ")");
  }
  if (!where.empty())
  {
    sql+= " WHERE ";
    for (size_t i= 0; i < where.size(); i++)
      sql+= (i ? " AND " : "") + where[i];
  }
  if (!exact && !m_q.group.empty())
  {
    sql+= " GROUP BY ";
    for (size_t i= 0; i < m_q.group.size(); i++)
    {
      std::string s;
      const bool ok= m_mode == Agg_mode::NONE
                          ? translate_plain(*m_q.group[i], &s)
                          : group_value(*m_q.group[i], &s);
      if (!ok) return fail("a GROUP BY expression cannot be computed");
      sql+= (i ? ", " : "") + s + (m_q.group_desc[i] ? " DESC" : "");
    }
  }
  if (!having.empty())
  {
    sql+= " HAVING ";
    for (size_t i= 0; i < having.size(); i++)
      sql+= (i ? " AND " : "") + having[i];
  }
  std::string order;
  for (const Order_item &o : m_q.order)
  {
    std::string s;
    if (o.position > 0)
      s= std::to_string(o.position);
    else if (!translate(*o.expr, false, &s))
      return fail("an ORDER BY expression cannot be computed");
    order+= (order.empty() ? "" : ", ") + s + (o.desc ? " DESC" : "");
  }
  if (order.empty() && exact && (m_st->ordered || !m_q.limit.empty()))
  {
    /* GROUP BY orders the rows */
    for (size_t i= 0; i < m_q.group.size(); i++)
    {
      std::string s;
      if (!group_value(*m_q.group[i], &s))
        return fail("a GROUP BY expression cannot be computed");
      order+= (i ? ", " : "") + s + (m_q.group_desc[i] ? " DESC" : "");
    }
  }
  if (!order.empty()) sql+= " ORDER BY " + order;
  sql+= m_q.limit;
  c->sql= std::move(sql);
  return true;
}

bool Matcher::load_tables()
{
  for (const Instance &in : m_v.block.insts)
  {
    const Table_info *info= m_st->catalog->get(in.db, in.table);
    if (info == nullptr || !info->base_table)
      return fail("table " + in.db + "." + in.table + " cannot be read");
    m_vinfo.push_back(info);
  }
  return true;
}

bool Matcher::classify_view()
{
  for (const Expr_ptr &c : m_v.block.conjuncts)
  {
    Pred p;
    if (!classify(*c, false, &p))
      return fail("a column of the view is not in its table any more");
    m_view_preds.push_back(p);
  }
  for (const Pred &p : m_view_preds)
    if (p.kind == Pred::EQ) m_vc.merge(p.a, p.b);
  return true;
}

bool Matcher::analyse(std::vector<bool> *in_hub, bool *filters,
                      std::vector<std::string> *residuals)
{
  m_hub_mode= true;
  if (!load_tables() || !classify_view()) return false;
  *filters= false;
  for (const Pred &p : m_view_preds)
  {
    if (p.kind == Pred::RESIDUAL) residuals->push_back(p.expr->sig);
    /* an equality of two columns of one table filters too */
    std::set<int> insts;
    p.expr->instances(&insts);
    if (p.kind != Pred::EQ || insts.size() < 2) *filters= true;
  }
  if (!eliminate_extra_tables()) return false;
  *in_hub= m_alive;
  return true;
}

bool Matcher::run(Candidate *candidate)
{
  if (m_alias.empty()) return fail("no alias for the view");
  /* the definitions of the tables, as they are now */
  m_view_table= m_st->catalog->get(m_v.db, m_v.name);
  if (m_view_table == nullptr || !m_view_table->mview_table)
    return fail("the table of the view cannot be read");
  if (!load_tables()) return false;
  m_out_ok.assign(m_v.outputs.size(), -1);
  for (size_t i= 0; i < m_v.outputs.size(); i++)
  {
    const Expr &e= *m_v.block.select[i].expr;
    if (e.kind != Expr::COLUMN) continue;
    if (m_v.outputs[i].kind != View_output::PLAIN &&
        m_v.outputs[i].kind != View_output::GROUP)
      continue;
    m_simple_outputs[col_id(e.inst, e.column)].push_back(i);
  }

  /* the conjuncts of the query over S, and the others */
  m_is_local.assign(m_q.conjuncts.size(), false);
  for (size_t i= 0; i < m_q.conjuncts.size(); i++)
  {
    std::set<int> insts;
    m_q.conjuncts[i]->instances(&insts);
    bool local= !insts.empty();
    for (int inst : insts)
      if (m_q2v[inst] < 0) local= false;
    m_is_local[i]= local;
    if (!local) continue;
    Pred p;
    if (!classify(*m_q.conjuncts[i], true, &p))
      return fail("a column of the query is not in its table any more");
    m_local.push_back(p);
  }
  if (!classify_view()) return false;
  for (const Pred &p : m_local)
    if (p.kind == Pred::EQ) m_qc.merge(p.a, p.b);

  if (!eliminate_extra_tables()) return false;
  for (const auto &eq : m_fk_equalities) m_qc.merge(eq.first, eq.second);

  if (!decide_mode()) return false;

  std::vector<std::string> where;
  if (!compensate(&where)) return false;

  /* the same statement for both: EXACT may fail on an aggregate that
     only a regrouping computes */
  if (!build_sql(where, candidate))
  {
    if (m_mode != Agg_mode::EXACT) return false;
    why.clear();
    m_mode= Agg_mode::ROLLUP;
    if (!build_sql(where, candidate)) return false;
  }

  int replaced= 0, extra= 0;
  for (int q : m_v2q) (q >= 0 ? replaced : extra)++;
  candidate->score= {replaced,
                      m_v.is_aggregate ? 1 : 0,
                      m_mode == Agg_mode::EXACT ? 1 : 0,
                      -extra,
                      -m_compensations};
  return true;
}

bool same_table(const Instance &a, const Instance &b)
{
  return a.db == b.db && a.table == b.table;
}

/** The mappings of the view instances to the query (recursively). */
void enumerate(const View &view, const Block &q, bool partial, size_t j,
               std::vector<int> *v2q, std::vector<bool> *used,
               std::vector<std::vector<int>> *out, size_t limit)
{
  if (out->size() >= limit) return;
  if (j == v2q->size())
  {
    size_t mapped= 0;
    for (int x : *v2q)
      if (x >= 0) mapped++;
    if (mapped == 0) return;
    if ((!partial || view.is_aggregate) && mapped != q.insts.size()) return;
    out->push_back(*v2q);
    return;
  }
  for (size_t i= 0; i < q.insts.size(); i++)
  {
    if ((*used)[i] || !same_table(view.block.insts[j], q.insts[i])) continue;
    (*used)[i]= true;
    (*v2q)[j]= static_cast<int>(i);
    enumerate(view, q, partial, j + 1, v2q, used, out, limit);
    (*used)[i]= false;
  }
  if (!view.in_hub[j])
  {
    (*v2q)[j]= -1;
    enumerate(view, q, partial, j + 1, v2q, used, out, limit);
  }
}

/** The keys of the statement for the filter tree. */
void query_keys(const Registry &registry, const Block &q, Query_keys *keys)
{
  for (const Instance &in : q.insts)
  {
    const int id= registry.id(in.db + "." + in.table);
    if (id >= 0) keys->tables.push_back(id);
  }
  for (const Expr_ptr &c : q.conjuncts)
  {
    const int id= registry.id(c->sig);
    if (id >= 0) keys->residuals.push_back(id);
  }
  for (auto *v : {&keys->tables, &keys->residuals})
  {
    std::sort(v->begin(), v->end());
    v->erase(std::unique(v->begin(), v->end()), v->end());
  }
}

} // namespace

/** Is it the same expression, as it is written? */
static bool is_same(const Expr &a, const Expr &b)
{
  if (a.kind != b.kind || a.inst != b.inst || !same_ci(a.column, b.column) ||
      a.sig != b.sig || a.lit.key != b.lit.key || a.param != b.param ||
      a.kids.size() != b.kids.size())
    return false;
  for (size_t i= 0; i < a.kids.size(); i++)
    if (!is_same(*a.kids[i], *b.kids[i])) return false;
  return true;
}

/** Call a function for the columns outside of aggregate functions, until it
    returns false. */
static bool each_column(const Expr &e, const std::function<bool(const Expr &)> &f)
{
  if (e.kind == Expr::AGG || e.from_select) return true;
  if (e.kind == Expr::COLUMN) return f(e);
  for (const Expr_ptr &kid : e.kids)
    if (!each_column(*kid, f)) return false;
  return true;
}

/**
  The errors that the server finds in the use of columns with GROUP BY. The
  statement on the view could be executed without them, and would then fail
  or not with the state of the view.
*/
static bool has_grouping_error(const Block &q, bool only_full_group_by)
{
  if (!q.aggregated()) return false;
  const auto is_in= [](const std::vector<const Expr*> &list, const Expr &e)
  {
    for (const Expr *other : list)
      if (is_same(*other, e)) return true;
    return false;
  };
  std::vector<const Expr*> columns, others;
  for (const Expr_ptr &g : q.group)
    (g->kind == Expr::COLUMN ? columns : others).push_back(g.get());
  const auto is_grouped= [&](const Expr &e) { return is_in(columns, e); };
  if (only_full_group_by)
  {
    for (const Select_item &item : q.select)
    {
      /* An expression of GROUP BY is known once */
      auto same= std::find_if(others.begin(), others.end(),
                              [&](const Expr *e)
                              { return is_same(*e, *item.expr); });
      if (same != others.end())
        others.erase(same);
      else if (!each_column(*item.expr, is_grouped))
        return true;
    }
  }
  /* HAVING knows the columns of GROUP BY and of the select list */
  for (const Select_item &item : q.select)
    if (item.expr->kind == Expr::COLUMN) columns.push_back(item.expr.get());
  for (const Expr_ptr &h : q.having)
    if (!each_column(*h, is_grouped)) return true;
  return false;
}

bool is_temporary(THD *thd, const std::string &db, const std::string &table)
{
  const LEX_CSTRING db_name= {db.data(), db.size()};
  const LEX_CSTRING table_name= {table.data(), table.size()};
  TABLE_LIST tl;
  tl.init_one_table(&db_name, &table_name, nullptr, TL_READ);
  return thd->find_temporary_table(&tl, THD::TMP_TABLE_ANY);
}

bool can_select(THD *thd, const std::string &db, const std::string &table)
{
  const LEX_CSTRING db_name= {db.data(), db.size()};
  const LEX_CSTRING table_name= {table.data(), table.size()};
  TABLE_LIST tl;
  tl.init_one_table(&db_name, &table_name, nullptr, TL_READ);
  /*
    The check passes if there is a privilege on any column, as the server
    looks at the columns later. It does not in the rewritten statement: the
    privilege has to be the one on the whole table.
  */
  return !check_table_access(thd, SELECT_ACL, &tl, false, 1, true) &&
         (tl.grant.privilege & SELECT_ACL);
}

bool analyse_view_tables(THD *thd, View *view, Catalog *catalog,
                         std::vector<std::string> *residuals, std::string *why)
{
  static const Options options;
  Block no_query;
  Statement st(thd, options, &no_query, catalog, nullptr, nullptr);
  Matcher matcher(&st, *view, std::vector<int>(view->block.insts.size(), -1));
  if (!matcher.analyse(&view->in_hub, &view->filters, residuals))
  {
    *why= matcher.why;
    return true;
  }
  return false;
}

bool rewrite_block(THD *thd, const Block_context &context, SELECT_LEX *sl,
                   bool statement, const Registry &registry, Catalog *catalog,
                   const Options &options, Block_rewrite *result,
                   std::vector<std::string> *notes, Counters *counters)
{
  std::string why;
  Block q;
  if (make_block(thd, context, sl, catalog, false, &q, &why))
  {
    if (options.trace) notes->push_back("the query is not used: " + why);
    return false;
  }

  if (has_grouping_error(q, thd->variables.sql_mode & MODE_ONLY_FULL_GROUP_BY))
  {
    if (options.trace)
      notes->push_back("the query is not used: a column that is not in GROUP "
                       "BY");
    return false;
  }

  Statement st(thd, options, &q, catalog, notes, counters);
  st.only_full_group_by= thd->variables.sql_mode & MODE_ONLY_FULL_GROUP_BY;
  st.ordered= statement;
  st.rounds= context.rounds;

  /* the candidate views */
  std::vector<int> views;
  if (options.use_filter_tree)
  {
    Query_keys keys;
    query_keys(registry, q, &keys);
    registry.tree.search(keys, q.aggregated() || q.distinct, &views);
  }
  else
  {
    for (size_t i= 0; i < registry.views.size(); i++)
      views.push_back(static_cast<int>(i));
  }

  Candidate best;
  const View *best_view= nullptr;
  for (int index : views)
  {
    const View &view= registry.views[index];
    if (view.refresh_mode == Mview_refresh_mode::SYNCHRONOUS)
    {
      if (!mview_is_maintained(view.db, view.name, view.epoch))
      {
        st.note(view, "not maintained now (the MVIEW_REFRESH daemon does not "
                      "keep it current)");
        continue;
      }
      if (!options.sync_current)
      {
        st.note(view, "the MVIEW_REFRESH daemon has not applied the last "
                      "transaction of this session yet");
        continue;
      }
    }
    else if (!options.use_manual)
    {
      st.note(view, "REFRESH MANUAL (see mview_rewrite_use_manual_views)");
      continue;
    }
    if (is_temporary(thd, view.db, view.name))
    {
      st.note(view, "the session has a temporary table with its name");
      continue;
    }
    if (view.time_zone_dependent && !options.session_utc)
    {
      st.note(view, "it has TIMESTAMP values, which are computed in UTC, and "
                    "the time zone of the session is not UTC");
      continue;
    }
    if (view.is_aggregate && !q.aggregated() && !q.distinct)
    {
      st.note(view, "an aggregate view for a query without aggregation");
      continue;
    }
    counters->candidates++;
    std::vector<std::vector<int>> mappings;
    std::vector<int> v2q(view.block.insts.size(), -1);
    std::vector<bool> used(q.insts.size(), false);
    enumerate(view, q, options.partial, 0, &v2q, &used, &mappings, 256);
    if (mappings.empty())
    {
      st.note(view, "its tables are not the tables of the query");
      continue;
    }
    bool privilege_checked= false;
    for (const std::vector<int> &mapping : mappings)
    {
      size_t replaced= 0;
      for (int x : mapping)
        if (x >= 0) replaced++;
      /* a join view that neither joins nor filters is not cheaper than
         its one table */
      if (!view.is_aggregate && replaced == 1 && !view.filters)
      {
        st.note(view, "it would replace one table without filtering it");
        continue;
      }
      Matcher matcher(&st, view, mapping);
      Candidate c;
      if (!matcher.run(&c))
      {
        st.note(view, matcher.why);
        continue;
      }
      if (!privilege_checked)
      {
        privilege_checked= true;
        if (!can_select(thd, view.db, view.name))
        {
          st.note(view, "no SELECT privilege on the view");
          break;
        }
      }
      std::vector<unsigned> params;
      st.note(view, "matches: " + print_params(c.sql, &params));
      if (!best_view || c.score > best.score)
      {
        best= std::move(c);
        best_view= &view;
      }
    }
  }
  if (!best_view) return false;

  /*
    The names and the literals are printed in the character sets of the
    server: they have to be read in the same one.
  */
  const CHARSET_INFO *client= thd->variables.character_set_client;
  if (std::any_of(best.sql.begin(), best.sql.end(),
                  [](char c) { return (uchar) c >= 0x80; }) &&
      (!is_supported_parser_charset(client) || client->mbmaxlen < 3 ||
       strncmp(client->cs_name.str, "utf8", 4) ||
       !my_charset_same(client, thd->variables.collation_connection)))
  {
    if (options.trace)
      notes->push_back("not rewritten: character_set_client and "
                       "collation_connection are not UTF-8, and the query has "
                       "characters that are not ASCII");
    return false;
  }

  result->tables.push_back({best_view->db, best_view->name,
                            catalog->get(best_view->db, best_view->name)->
                              version});
  /* the statement must be allowed as it is: then it is rewritten */
  for (const Instance &in : q.insts)
  {
    if (!can_select(thd, in.db, in.table))
    {
      if (options.trace)
        notes->push_back("not rewritten: no SELECT privilege on " +
                         quote(in.db) + "." + quote(in.table));
      return false;
    }
    result->tables.push_back({in.db, in.table, in.info->version});
  }
  result->sql= best.sql;
  result->synchronous=
    best_view->refresh_mode == Mview_refresh_mode::SYNCHRONOUS;
  return true;
}

} // namespace mv_rewrite
