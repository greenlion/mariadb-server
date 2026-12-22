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
  @file plugin/mview_rewrite/mv_expr.cc

  Expressions and query blocks made from a parsed (not resolved) query
  block, and the comparison of literals for ranges.

  An operator is printed with Item::print() after its operands that are
  not constant have been replaced by placeholder columns; the text around
  the placeholders becomes Expr::pieces.  Printing an expression with other
  operands (columns of a view) then only puts their SQL between the pieces.
  Constant operands stay in the text.
*/

#include "mview_rewrite.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include "item_func.h"
#include "item_row.h"
#include "item_sum.h"
#include "my_decimal.h"
#include "sql_select.h"
#include "sql_time.h"

namespace mv_rewrite {

std::string quote(const std::string &name)
{
  std::string res;
  res.reserve(name.size() + 2);
  res.push_back('`');
  for (const char c : name)
  {
    if (c == '`') res.push_back('`');
    res.push_back(c);
  }
  res.push_back('`');
  return res;
}

void Expr::instances(std::set<int> *out) const
{
  if (kind == COLUMN) out->insert(inst);
  for (const Expr_ptr &kid : kids) kid->instances(out);
}

/* ------------------------------------------------------------------ */
/* Literals                                                            */
/* ------------------------------------------------------------------ */

namespace {

bool is_ascii(const std::string &s)
{
  for (const unsigned char c : s)
    if (c >= 0x80) return false;
  return true;
}

/** A date or datetime literal as a packed datetime. */
bool temporal_value(const Literal &lit, bool date_only, long long *packed)
{
  if (lit.kind != Literal::STRING && lit.kind != Literal::TEMPORAL)
    return false;
  if (!is_ascii(lit.bytes))
    return false;
  MYSQL_TIME ltime;
  MYSQL_TIME_STATUS status;
  my_time_status_init(&status);
  if (str_to_datetime_or_date(lit.bytes.data(), lit.bytes.size(), &ltime, 0,
                              &status) ||
      status.warnings || !ltime.month || !ltime.day)
    return false;
  if (ltime.time_type == MYSQL_TIMESTAMP_DATETIME)
  {
    if (date_only)
      return false;
  }
  else if (ltime.time_type != MYSQL_TIMESTAMP_DATE)
    return false;
  *packed= pack_time(&ltime);
  return true;
}

int compare_doubles(double a, double b) { return a < b ? -1 : (a > b ? 1 : 0); }

}  // namespace

bool compare_literals(const Literal &a, const Literal &b,
                      const Column_info &column, int *result)
{
  switch (column.tclass) {
    case Type_class::INT:
    case Type_class::DECIMAL:
    {
      /* Compared to a floating point number, both are converted to it */
      if (a.kind != Literal::NUMBER || b.kind != Literal::NUMBER ||
          !a.exact || !b.exact)
        return false;
      const auto convert= [](const std::string &number, my_decimal *to)
      {
        char *end= const_cast<char*>(number.data()) + number.size();
        return str2my_decimal(0, number.data(), to, &end);
      };
      my_decimal da, db;
      if (convert(a.number, &da) || convert(b.number, &db))
        return false;
      *result= my_decimal_cmp(&da, &db);
      return true;
    }
    case Type_class::REAL:
      if (a.kind != Literal::NUMBER || b.kind != Literal::NUMBER)
        return false;
      *result= compare_doubles(std::strtod(a.number.c_str(), nullptr),
                               std::strtod(b.number.c_str(), nullptr));
      return true;
    case Type_class::STRING:
    {
      if (a.kind != Literal::STRING || b.kind != Literal::STRING)
        return false;
      CHARSET_INFO *cs= column.charset;
      if (cs == nullptr || cs->mbminlen != 1 || !is_ascii(a.bytes) ||
          !is_ascii(b.bytes))
        return false;
      const int r= cs->strnncollsp(a.bytes.data(), a.bytes.size(),
                                   b.bytes.data(), b.bytes.size());
      *result= r < 0 ? -1 : (r > 0 ? 1 : 0);
      return true;
    }
    case Type_class::DATE:
    case Type_class::DATETIME:
    case Type_class::TIMESTAMP:
    {
      const bool date_only= column.tclass == Type_class::DATE;
      long long pa, pb;
      if (!temporal_value(a, date_only, &pa) ||
          !temporal_value(b, date_only, &pb))
        return false;
      *result= pa < pb ? -1 : (pa > pb ? 1 : 0);
      return true;
    }
    default:
      return false;
  }
}

bool literal_fits(const Literal &lit, const Column_info &column)
{
  int dummy;
  return compare_literals(lit, lit, column, &dummy);
}

bool equivalence_compatible(const Column_info &a, const Column_info &b)
{
  if (a.tclass != b.tclass || a.tclass == Type_class::NONE) return false;
  if (a.tclass == Type_class::STRING) return a.charset == b.charset;
  return true;
}

/* ------------------------------------------------------------------ */
/* Building expressions                                                */
/* ------------------------------------------------------------------ */

namespace {

/** Functions whose evaluation has effects or depends on how often they
    are evaluated: a statement with them is not rewritten. */
bool banned_function(const char *name)
{
  static const char *const banned[]=
  {
    "sleep", "get_lock", "release_lock", "release_all_locks", "is_free_lock",
    "is_used_lock", "benchmark", "last_insert_id", "found_rows", "row_count",
    "master_pos_wait", "master_gtid_wait", "nextval", "setval", "lastval",
    "rand", "random_bytes", "uuid", "uuid_v4", "uuid_v7", "uuid_short",
    "sys_guid", "sysdate", "rownum", "load_file", "encrypt"
  };
  for (const char *b : banned)
    if (!strncasecmp(name, b, strlen(b)) &&
        (name[strlen(b)] == 0 || name[strlen(b)] == '('))
      return true;
  return false;
}

/** What a reference in a clause may resolve to. */
enum class Clause
{
  PLAIN,     ///< FROM columns (WHERE, ON, select list)
  GROUP_BY,  ///< columns, then select expressions
  HAVING,    ///< columns, then select expressions
  ORDER_BY   ///< select expressions, then columns
};

class Builder
{
public:
  Builder(THD *thd, const Block_context &context, Block *block, bool view,
          std::string *why)
      : m_thd(thd), m_context(context), m_block(block), m_view(view),
        m_why(why) {}

  Expr_ptr build(Item *item, Clause clause);
  /** The expression of select item `index` (a copy). */
  Expr_ptr select_expr(size_t index);
  /** The number of the parameter in the statement */
  unsigned param_number(const Item *item) const;

  bool fail(const std::string &why)
  {
    if (m_why->empty()) *m_why= why;
    return true;
  }

private:
  Expr_ptr fail_null(const std::string &why)
  {
    fail(why);
    return nullptr;
  }
  Expr_ptr column(Item_ident *ident, Clause clause);
  bool resolve_column(const char *db, const char *table, const char *field,
                      int *inst, std::string *column, bool *ambiguous);
  int resolve_alias(const char *field);
  Expr_ptr literal(Item *item);
  Expr_ptr operation(Item *item, Clause clause);
  bool print_with_placeholders(Item *item, const std::vector<Item **> &refs,
                               Expr *e);
  void relax_string_keys(Expr *e);
  std::string print(Item *item);
  Item_field *placeholder(size_t i);

  THD *m_thd;
  const Block_context &m_context;
  Block *m_block;
  bool m_view;
  std::string *m_why;
  std::vector<Item_field *> m_placeholders;
  std::vector<std::string> m_tokens;
};

std::string Builder::print(Item *item)
{
  StringBuffer<1024> buffer(m_thd->charset());
  item->print(&buffer, QT_ORDINARY);
  return std::string(buffer.ptr(), buffer.length());
}

Item_field *Builder::placeholder(size_t i)
{
  while (m_placeholders.size() <= i)
  {
    const std::string name= "mv$ph$" + std::to_string(m_placeholders.size());
    const LEX_CSTRING text=
      {m_thd->strmake(name.data(), name.size()), name.size()};
    Item_field *ph= text.str == nullptr ? nullptr :
                    new (m_thd->mem_root) Item_field(m_thd, nullptr, text);
    if (ph == nullptr) return nullptr;
    m_placeholders.push_back(ph);
    m_tokens.push_back(print(ph));
  }
  return m_placeholders[i];
}

unsigned Builder::param_number(const Item *item) const
{
  unsigned number= m_context.first_param;
  List_iterator_fast<Item_param> it(m_context.lex->param_list);
  while (const Item_param *param= it++)
  {
    if (param == item)
      return number;
    number++;
  }
  DBUG_ASSERT(0);
  return 0;
}

Expr_ptr copy_expr(const Expr &e)
{
  auto c= std::make_unique<Expr>();
  c->kind= e.kind;
  c->inst= e.inst;
  c->column= e.column;
  c->star_table= e.star_table;
  c->lit= e.lit;
  c->param= e.param;
  c->is_row= e.is_row;
  c->pieces= e.pieces;
  c->slots= e.slots;
  for (const Expr_ptr &kid : e.kids) c->kids.push_back(copy_expr(*kid));
  c->functype= e.functype;
  c->negated= e.negated;
  c->sumfunc= e.sumfunc;
  c->distinct= e.distinct;
  c->count_star= e.count_star;
  c->sig= e.sig;
  c->has_agg= e.has_agg;
  return c;
}

Expr_ptr Builder::select_expr(size_t index)
{
  return copy_expr(*m_block->select[index].expr);
}

bool same_name(const char *a, const std::string &b)
{
  return Lex_ident_column(Lex_cstring_strlen(a)).
           streq(LEX_CSTRING{b.data(), b.size()});
}

bool same_alias(const char *a, const std::string &b)
{
  return Lex_ident_table(Lex_cstring_strlen(a)).
           streq(LEX_CSTRING{b.data(), b.size()});
}

bool Builder::resolve_column(const char *db, const char *table,
                             const char *field, int *inst,
                             std::string *column, bool *ambiguous)
{
  *inst= -1;
  *ambiguous= false;
  for (size_t i= 0; i < m_block->insts.size(); i++)
  {
    const Instance &in= m_block->insts[i];
    if (table != nullptr && table[0] != '\0')
    {
      if (!same_alias(table, in.alias)) continue;
      if (db != nullptr && db[0] != '\0')
      {
        /* db.table.column names a table that has no alias. */
        if (!same_alias(db, in.db) ||
            in.alias != in.table)
          continue;
      }
    }
    std::string name= field;
    if (in.info != nullptr)
    {
      const int c= in.info->find(field);
      if (c < 0) continue;
      name= in.info->columns[c].name;
    }
    else if (table == nullptr || table[0] == '\0')
    {
      continue;
    }
    if (*inst >= 0)
    {
      *ambiguous= true;
      return false;
    }
    *inst= static_cast<int>(i);
    *column= name;
  }
  return *inst >= 0;
}

int Builder::resolve_alias(const char *field)
{
  int found= -1;
  for (size_t i= 0; i < m_block->select.size(); i++)
  {
    if (same_name(field, m_block->select[i].name))
    {
      if (found >= 0) return -2;  // ambiguous
      found= static_cast<int>(i);
    }
  }
  return found;
}

bool same_column(const Expr &e, int inst, const std::string &column)
{
  return e.kind == Expr::COLUMN && e.inst == inst &&
         same_name(e.column.c_str(), column);
}

Expr_ptr Builder::column(Item_ident *ident, Clause clause)
{
  const char *field= ident->field_name.str;
  const char *table= ident->table_name.str;
  if (ident->with_ora_join()) return fail_null("outer joins");
  if (field == nullptr) return fail_null("a column without a name");
  if (m_view && (table == nullptr || table[0] == 0))
    return fail_null("an unqualified column in the definition");

  int inst;
  std::string name;
  bool ambiguous;
  const bool found= resolve_column(ident->db_name.str, table, field, &inst,
                                   &name, &ambiguous);
  if (ambiguous) return fail_null(std::string("column '") + field +
                                  "' is ambiguous");
  const bool unqualified= table == nullptr || table[0] == '\0';
  int alias= -1;
  if (unqualified && clause != Clause::PLAIN)
  {
    alias= resolve_alias(field);
    if (alias == -2)
      return fail_null(std::string("name '") + field + "' is ambiguous");
  }
  if (found && alias >= 0)
  {
    /* Both: fine if the select expression is that very column. */
    if (!same_column(*m_block->select[alias].expr, inst, name))
      return fail_null(std::string("name '") + field +
                       "' is a column and a select expression");
    alias= -1;
  }
  if (alias >= 0)
  {
    if (clause == Clause::ORDER_BY || !found)
    {
      Expr_ptr e= select_expr(alias);
      if (e) e->from_select= true;
      return e;
    }
  }
  if (!found)
    return fail_null(std::string("unknown column '") + field + "'");
  auto e= std::make_unique<Expr>();
  e->kind= Expr::COLUMN;
  e->inst= inst;
  e->column= name;
  e->sig= "?";
  return e;
}

Expr_ptr Builder::literal(Item *item)
{
  auto e= std::make_unique<Expr>();
  e->kind= Expr::LITERAL;
  Literal &lit= e->lit;
  lit.text= print(item);
  lit.key= lit.text;
  if (item->type() == Item::NULL_ITEM)
    lit.kind= Literal::NULL_VALUE;
  else if (item->type() == Item::CONST_ITEM && item->basic_const_item() &&
           dynamic_cast<Item_hex_constant *>(item) == nullptr)
  {
    switch (item->cmp_type()) {
    case INT_RESULT:
    {
      const longlong v= item->val_int();
      lit.kind= Literal::NUMBER;
      lit.exact= true;
      lit.number= item->unsigned_flag ?
                    std::to_string(static_cast<ulonglong>(v)) :
                    std::to_string(v);
      break;
    }
    case DECIMAL_RESULT:
    {
      my_decimal buffer;
      const my_decimal *d= item->val_decimal(&buffer);
      StringBuffer<DECIMAL_MAX_STR_LENGTH + 1> text;
      if (d == nullptr || d->to_string(&text)) break;
      lit.kind= Literal::NUMBER;
      lit.exact= true;
      lit.number.assign(text.ptr(), text.length());
      break;
    }
    case REAL_RESULT:
    {
      char text[64];
      snprintf(text, sizeof(text), "%.17g", item->val_real());
      lit.kind= Literal::NUMBER;
      lit.number= text;
      break;
    }
    case STRING_RESULT:
    {
      String buffer;
      const String *s= item->val_str(&buffer);
      if (s == nullptr) break;
      lit.kind= Literal::STRING;
      lit.bytes.assign(s->ptr(), s->length());
      lit.charset= item->collation.collation;
      /* However it was written: with or without its character set */
      lit.key= "'" + lit.bytes + "'@" +
               std::string(lit.charset->coll_name.str,
                           lit.charset->coll_name.length);
      break;
    }
    case TIME_RESULT:
      /* DATE'...' and TIMESTAMP'...' (not TIME'...') */
      if (item->field_type() == MYSQL_TYPE_DATE ||
          item->field_type() == MYSQL_TYPE_DATETIME)
      {
        const size_t open= lit.text.find('\'');
        const size_t close= lit.text.rfind('\'');
        if (open != std::string::npos && close > open)
        {
          lit.kind= Literal::TEMPORAL;
          lit.bytes= lit.text.substr(open + 1, close - open - 1);
        }
      }
      break;
    default:
      break;
    }
  }
  e->sig= lit.key;
  return e;
}

/** The operands of an item that prints as a text around them. */
bool operand_refs(Item *item, std::vector<Item **> *refs)
{
  switch (item->type()) {
  case Item::FUNC_ITEM:
  {
    Item_func *func= static_cast<Item_func *>(item);
    for (uint i= 0; i < func->argument_count(); i++)
      refs->push_back(&func->arguments()[i]);
    return true;
  }
  case Item::SUM_FUNC_ITEM:
  {
    Item_sum *sum= static_cast<Item_sum *>(item);
    for (uint i= 0; i < sum->get_arg_count(); i++)
      refs->push_back(&sum->arguments()[i]);
    return true;
  }
  case Item::COND_ITEM:
  {
    List_iterator<Item> it(*static_cast<Item_cond *>(item)->argument_list());
    while (it++ != nullptr) refs->push_back(it.ref());
    return true;
  }
  case Item::ROW_ITEM:
  {
    Item_row *row= static_cast<Item_row *>(item);
    for (uint i= 0; i < row->cols(); i++) refs->push_back(row->addr(i));
    return true;
  }
  default:
    return false;
  }
}

/** Print the item, and cut the text at its operands. */
bool Builder::print_with_placeholders(Item *item,
                                      const std::vector<Item **> &refs,
                                      Expr *e)
{
  std::vector<Item *> saved;
  for (size_t i= 0; i < refs.size(); i++)
    if (placeholder(i) == nullptr) return true;
  for (size_t i= 0; i < refs.size(); i++)
  {
    saved.push_back(*refs[i]);
    *refs[i]= m_placeholders[i];
  }
  const std::string text= print(item);
  for (size_t i= 0; i < refs.size(); i++) *refs[i]= saved[i];

  size_t pos= 0;
  std::string piece;
  while (pos < text.size())
  {
    size_t best= std::string::npos;
    int best_slot= -1;
    /* The tokens are quoted: none is the beginning of another one */
    for (size_t i= 0; i < refs.size(); i++)
    {
      const size_t at= text.find(m_tokens[i], pos);
      if (at < best)
      {
        best= at;
        best_slot= static_cast<int>(i);
      }
    }
    if (best_slot < 0)
    {
      piece+= text.substr(pos);
      break;
    }
    piece+= text.substr(pos, best - pos);
    e->pieces.push_back(piece);
    piece.clear();
    e->slots.push_back(best_slot);
    pos= best + m_tokens[best_slot].size();
  }
  e->pieces.push_back(piece);
  /* An operand that is not printed would be lost */
  for (size_t i= 0; i < refs.size(); i++)
    if (std::find(e->slots.begin(), e->slots.end(), static_cast<int>(i)) ==
        e->slots.end())
      return fail("an expression that hides an operand");
  return false;
}

/**
  In a comparison with a string column, the collation of a literal does not
  matter: the one of the column is used.
*/
void Builder::relax_string_keys(Expr *e)
{
  switch (e->functype) {
  case Item_func::EQ_FUNC:
  case Item_func::EQUAL_FUNC:
  case Item_func::NE_FUNC:
  case Item_func::LT_FUNC:
  case Item_func::LE_FUNC:
  case Item_func::GE_FUNC:
  case Item_func::GT_FUNC:
  case Item_func::LIKE_FUNC:
  case Item_func::BETWEEN:
  case Item_func::IN_FUNC:
    break;
  default:
    return;
  }
  bool string_column= false;
  for (const Expr_ptr &kid : e->kids)
  {
    if (kid->kind != Expr::COLUMN || !m_block->insts[kid->inst].info)
      continue;
    const Table_info *info= m_block->insts[kid->inst].info;
    const int c= info->find(kid->column);
    if (c >= 0 && info->columns[c].tclass == Type_class::STRING)
      string_column= true;
  }
  if (!string_column)
    return;
  for (const Expr_ptr &kid : e->kids)
  {
    if (kid->kind == Expr::LITERAL && kid->lit.kind == Literal::STRING &&
        kid->lit.charset != &my_charset_bin && is_ascii(kid->lit.bytes))
      kid->sig= kid->lit.key= "'" + kid->lit.bytes + "'";
  }
}

Expr_ptr Builder::operation(Item *item, Clause clause)
{
  auto e= std::make_unique<Expr>();
  e->kind= item->type() == Item::SUM_FUNC_ITEM ? Expr::AGG : Expr::OP;
  e->is_row= item->type() == Item::ROW_ITEM;

  if (item->type() == Item::FUNC_ITEM || item->type() == Item::COND_ITEM)
  {
    Item_func *func= static_cast<Item_func *>(item);
    e->functype= func->functype();
    switch (func->functype()) {
    case Item_func::FUNC_SP:
      return fail_null("stored functions");
    case Item_func::UDF_FUNC:
      return fail_null("loadable functions");
    case Item_func::SUSERVAR_FUNC:
      return fail_null("assignments to variables");
    case Item_func::FT_FUNC:
      return fail_null("full-text search");
    case Item_func::BETWEEN:
    case Item_func::IN_FUNC:
      e->negated= static_cast<Item_func_opt_neg *>(func)->negated;
      break;
    default:
      break;
    }
    if (banned_function(func->func_name()))
      return fail_null(std::string("function ") + func->func_name());
  }
  else if (item->type() == Item::SUM_FUNC_ITEM)
  {
    Item_sum *sum= static_cast<Item_sum *>(item);
    switch (sum->sum_func()) {
    case Item_sum::COUNT_FUNC:
    case Item_sum::COUNT_DISTINCT_FUNC:
    case Item_sum::SUM_FUNC:
    case Item_sum::SUM_DISTINCT_FUNC:
    case Item_sum::AVG_FUNC:
    case Item_sum::AVG_DISTINCT_FUNC:
    case Item_sum::MIN_FUNC:
    case Item_sum::MAX_FUNC:
    case Item_sum::STD_FUNC:
    case Item_sum::VARIANCE_FUNC:
    case Item_sum::SUM_BIT_FUNC:
      break;
    default:
      return fail_null(std::string("aggregate function ") + sum->func_name());
    }
    if (clause == Clause::GROUP_BY)
      return fail_null("an aggregate function in GROUP BY");
    e->sumfunc= sum->sum_func();
    e->distinct= sum->has_with_distinct();
    e->has_agg= true;
  }

  std::vector<Item **> refs;
  if (!operand_refs(item, &refs))
    return fail_null("an expression of an unknown kind");
  bool constant= e->kind != Expr::AGG && !e->is_row;
  for (Item **ref : refs)
  {
    Expr_ptr kid= build(*ref, clause);
    if (kid == nullptr) return nullptr;
    if (kid->kind == Expr::STAR) return fail_null("* in an expression");
    if (kid->has_agg && e->kind == Expr::AGG)
      return fail_null("nested aggregate functions");
    if (kid->kind != Expr::LITERAL) constant= false;
    e->has_agg= e->has_agg || kid->has_agg;
    e->kids.push_back(std::move(kid));
  }
  if (e->sumfunc == Item_sum::COUNT_FUNC && e->kids.size() == 1 &&
      e->kids[0]->kind == Expr::LITERAL &&
      e->kids[0]->lit.kind != Literal::NULL_VALUE &&
      e->kids[0]->lit.kind != Literal::OTHER)
    e->count_star= true;

  /* A constant expression: a literal for the matching. */
  if (constant) return literal(item);
  relax_string_keys(e.get());
  if (print_with_placeholders(item, refs, e.get())) return nullptr;

  /* The signature: pieces with the signatures of the operands. */
  std::string sig= e->pieces[0];
  for (size_t i= 0; i < e->slots.size(); i++)
  {
    sig+= e->kids[e->slots[i]]->sig;
    sig+= e->pieces[i + 1];
  }
  e->sig= std::move(sig);
  return e;
}

Expr_ptr Builder::build(Item *item, Clause clause)
{
  switch (item->type()) {
  case Item::FIELD_ITEM:
  case Item::REF_ITEM:
  {
    Item_ident *ident= static_cast<Item_ident *>(item);
    if (ident->field_name.str == star_clex_str.str)
    {
      auto e= std::make_unique<Expr>();
      e->kind= Expr::STAR;
      if (ident->table_name.str != nullptr)
        e->star_table= ident->table_name.str;
      if (ident->db_name.str != nullptr && ident->db_name.str[0] != '\0')
        return fail_null("db.table.*");
      return e;
    }
    return column(ident, clause);
  }
  case Item::CONST_ITEM:
  case Item::NULL_ITEM:
    return literal(item);
  case Item::PARAM_ITEM:
  {
    auto e= std::make_unique<Expr>();
    e->kind= Expr::PARAM;
    e->param= param_number(item);
    e->sig= param_marker(e->param);
    return e;
  }
  case Item::FUNC_ITEM:
  case Item::COND_ITEM:
  case Item::SUM_FUNC_ITEM:
  case Item::ROW_ITEM:
    return operation(item, clause);
  case Item::SUBSELECT_ITEM:
    return fail_null("subqueries");
  case Item::WINDOW_FUNC_ITEM:
    return fail_null("window functions");
  default:
    return fail_null("an expression of an unknown kind");
  }
}

/** Add the conjuncts of a condition. */
bool add_conjuncts(Builder *builder, Item *cond, Clause clause,
                   std::vector<Expr_ptr> *out)
{
  if (cond == nullptr) return false;
  if (cond->type() == Item::COND_ITEM &&
      static_cast<Item_cond *>(cond)->functype() == Item_func::COND_AND_FUNC)
  {
    List_iterator<Item> it(*static_cast<Item_cond *>(cond)->argument_list());
    while (Item *arg= it++)
      if (add_conjuncts(builder, arg, clause, out)) return true;
    return false;
  }
  Expr_ptr e= builder->build(cond, clause);
  if (e == nullptr) return true;
  if (e->kind == Expr::STAR) return builder->fail("* in a condition");
  out->push_back(std::move(e));
  return false;
}

/** The ON conditions of a join nest; only inner joins. */
bool add_join_conditions(Builder *builder, List<TABLE_LIST> *nest,
                         std::vector<Expr_ptr> *out)
{
  List_iterator_fast<TABLE_LIST> it(*nest);
  while (TABLE_LIST *tl= it++)
  {
    if (tl->outer_join) return builder->fail("outer joins");
    if (tl->is_natural_join || tl->natural_join || tl->join_using_fields)
      return builder->fail("NATURAL JOIN and JOIN ... USING");
    if (tl->nested_join &&
        add_join_conditions(builder, &tl->nested_join->join_list, out))
      return true;
    if (tl->on_expr && add_conjuncts(builder, tl->on_expr, Clause::PLAIN, out))
      return true;
  }
  return false;
}

/** LIMIT and OFFSET: a number or a parameter. */
bool add_limit(Builder *builder, Item *item, std::string *sql)
{
  if (item->type() == Item::PARAM_ITEM)
    *sql+= param_marker(builder->param_number(item));
  else if (item->basic_const_item() && item->cmp_type() == INT_RESULT)
    *sql+= std::to_string(static_cast<ulonglong>(item->val_int()));
  else
    return builder->fail("LIMIT that is not a number");
  return false;
}

/** A number in ORDER BY or GROUP BY is the position of a select item. */
bool position(Builder *builder, Item *item, size_t columns, int *result)
{
  *result= 0;
  /* A parameter could be a number as well */
  if (item->type() == Item::PARAM_ITEM)
    return builder->fail("a parameter as an ORDER BY or GROUP BY expression");
  if (!item->is_order_clause_position()) return false;
  const longlong pos= item->val_int();
  if (pos < 1 || pos > static_cast<longlong>(columns))
    return builder->fail("a wrong ORDER BY or GROUP BY position");
  *result= static_cast<int>(pos);
  return false;
}

} // namespace

std::string param_marker(unsigned param)
{
  return "\x01" + std::to_string(param) + "\x02";
}

std::string print_params(const std::string &sql, std::vector<unsigned> *params)
{
  std::string out;
  size_t pos= 0, at;
  while ((at= sql.find('\x01', pos)) != std::string::npos)
  {
    const size_t end= sql.find('\x02', at);
    out.append(sql, pos, at - pos);
    out+= "?";
    params->push_back(std::stoul(sql.substr(at + 1, end - at - 1)));
    pos= end + 1;
  }
  return out.append(sql, pos, std::string::npos);
}

std::string operand_sql(const Expr &e, const std::string &sql)
{
  bool atomic= true;
  if (e.kind == Expr::LITERAL)
    atomic= e.lit.kind != Literal::OTHER &&
            (e.lit.kind != Literal::NUMBER || sql[0] != '-');
  else if (e.kind == Expr::OP && !e.is_row && !e.pieces.empty())
  {
    /* f(...) needs none; a + b and CASE do */
    const std::string &first= e.pieces.front(), &last= e.pieces.back();
    size_t i= 0;
    while (i < first.size() && (my_isalnum(system_charset_info, first[i]) ||
                                first[i] == '_'))
      i++;
    atomic= i > 0 && i < first.size() && first[i] == '(' &&
            first.find(')') == std::string::npos && !last.empty() &&
            last.back() == ')';
  }
  return atomic ? sql : "(" + sql + ")";
}

bool make_block(THD *thd, const Block_context &context, SELECT_LEX *sl,
                Catalog *catalog, bool view, Block *block, std::string *why)
{
  Builder builder(thd, context, block, view, why);

  if (!sl->table_list.elements) return builder.fail("no tables");
  if (sl->first_inner_unit() != nullptr)
    return builder.fail("subqueries or derived tables");
  if (sl->tvc) return builder.fail("VALUES");
  if (sl->have_window_funcs() || sl->window_specs.elements)
    return builder.fail("window functions");
  if (sl->olap != UNSPECIFIED_OLAP_TYPE) return builder.fail("WITH ROLLUP");
  if (sl->options & OPTION_FOUND_ROWS)
    return builder.fail("SQL_CALC_FOUND_ROWS");
  if (sl->parsed_optimizer_hints) return builder.fail("optimizer hints");
  if (sl->with_rownum) return builder.fail("ROWNUM");

  for (TABLE_LIST *tl= sl->table_list.first; tl; tl= tl->next_local)
  {
    if (tl->table_function) return builder.fail("table functions");
    if (tl->derived || tl->with) return builder.fail("derived tables");
    if (tl->schema_table) return builder.fail("INFORMATION_SCHEMA");
#ifdef WITH_PARTITION_STORAGE_ENGINE
    if (tl->partition_names && tl->partition_names->elements)
      return builder.fail("partition selection");
#endif
    if (tl->vers_conditions.is_set()) return builder.fail("FOR SYSTEM_TIME");
    if (tl->lock_type != TL_READ_DEFAULT && tl->lock_type != TL_READ &&
        tl->lock_type != TL_READ_HIGH_PRIORITY && tl->lock_type != TL_UNLOCK)
      return builder.fail("locking reads");
    if (!tl->db.length || !tl->table_name.length)
      return builder.fail("a table without a schema");
    Instance in;
    in.db.assign(tl->db.str, tl->db.length);
    in.table.assign(tl->table_name.str, tl->table_name.length);
    in.alias.assign(tl->alias.str, tl->alias.length);
    if (context.ctes && !tl->is_fqtn)
      for (const std::string &cte : *context.ctes)
        if (same_alias(cte.c_str(), in.table))
          return builder.fail("it reads the common table expression " +
                              quote(cte));
    if (!view && thd->find_temporary_table(tl, THD::TMP_TABLE_ANY))
      return builder.fail("temporary tables");
    in.info= catalog->get(in.db, in.table);
    if (in.info == nullptr)
      return builder.fail("table " + in.db + "." + in.table +
                          " cannot be read now");
    if (!in.info->base_table || in.info->mview_table)
      return builder.fail("table " + in.db + "." + in.table +
                          " is not a base table that a view can have");
    block->insts.push_back(std::move(in));
  }

  /* FROM and WHERE */
  if (add_join_conditions(&builder, &sl->top_join_list, &block->conjuncts))
    return true;
  if (add_conjuncts(&builder, sl->where, Clause::PLAIN, &block->conjuncts))
    return true;

  /* the select list */
  List_iterator_fast<Item> it(sl->item_list);
  while (Item *item= it++)
  {
    Expr_ptr e= builder.build(item, Clause::PLAIN);
    if (e == nullptr) return true;
    if (e->kind == Expr::STAR)
    {
      bool any= false;
      for (size_t i= 0; i < block->insts.size(); i++)
      {
        const Instance &in= block->insts[i];
        if (!e->star_table.empty() && !same_alias(e->star_table.c_str(),
                                                  in.alias))
          continue;
        if (in.info == nullptr) return builder.fail("* without definitions");
        for (const Column_info &c : in.info->columns)
        {
          if (c.invisible) continue;
          Select_item s;
          s.expr= std::make_unique<Expr>();
          s.expr->kind= Expr::COLUMN;
          s.expr->inst= static_cast<int>(i);
          s.expr->column= c.name;
          s.expr->sig= "?";
          s.name= c.name;
          block->select.push_back(std::move(s));
          any= true;
        }
      }
      if (!any) return builder.fail("* of an unknown table");
      continue;
    }
    Select_item s;
    if (item->name.str) s.name.assign(item->name.str, item->name.length);
    /* the name must be an alias of the rewritten statement */
    if (s.name.empty() || s.name.back() == ' ' || s.name.size() >= 256)
      return builder.fail("a select expression without a usable name");
    block->has_agg= block->has_agg || e->has_agg;
    s.expr= std::move(e);
    block->select.push_back(std::move(s));
  }
  block->distinct= sl->options & SELECT_DISTINCT;

  /* GROUP BY */
  for (ORDER *ord= sl->group_list.first; ord != nullptr; ord= ord->next)
  {
    int pos;
    if (position(&builder, *ord->item, block->select.size(), &pos))
      return true;
    Expr_ptr e= pos ? builder.select_expr(pos - 1) :
                      builder.build(*ord->item, Clause::GROUP_BY);
    if (e == nullptr) return true;
    if (e->has_agg) return builder.fail("an aggregate function in GROUP BY");
    block->group.push_back(std::move(e));
    block->group_desc.push_back(ord->direction == ORDER::ORDER_DESC);
  }

  if (view) return false;

  /* HAVING */
  if (add_conjuncts(&builder, sl->having, Clause::HAVING,
                    &block->having))
    return true;
  for (const Expr_ptr &h : block->having)
    block->has_agg= block->has_agg || h->has_agg;

  if (!block->having.empty() && !block->aggregated())
    return builder.fail("HAVING without aggregation");

  /* ORDER BY */
  for (ORDER *ord= sl->order_list.first; ord != nullptr; ord= ord->next)
  {
    Order_item o;
    int pos;
    o.desc= ord->direction == ORDER::ORDER_DESC;
    if (position(&builder, *ord->item, block->select.size(), &pos))
      return true;
    if (pos)
      o.position= pos;
    else
    {
      o.expr= builder.build(*ord->item, Clause::ORDER_BY);
      if (o.expr == nullptr) return true;
      if (o.expr->kind == Expr::STAR) return builder.fail("ORDER BY *");
      block->has_agg= block->has_agg || o.expr->has_agg;
    }
    block->order.push_back(std::move(o));
  }

  /* LIMIT */
  const Lex_select_limit &limit= sl->limit_params;
  if (limit.with_ties) return builder.fail("WITH TIES");
  if (limit.select_limit)
  {
    block->limit= " LIMIT ";
    if (limit.offset_limit)
    {
      if (add_limit(&builder, limit.offset_limit, &block->limit)) return true;
      block->limit+= ", ";
    }
    if (add_limit(&builder, limit.select_limit, &block->limit)) return true;
  }
  else if (limit.offset_limit)
    return builder.fail("OFFSET without LIMIT");
  return false;
}

}  // namespace mv_rewrite
